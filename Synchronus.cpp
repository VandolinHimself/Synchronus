// Synchronus - single-executable timer resolution tuner and service.
//
//   Synchronus.exe                       Open the GUI.
//   Synchronus.exe --cli                 The same flow in a console.
//   Synchronus.exe --benchmark           Benchmark only (no changes installed).
//   Synchronus.exe --install             Benchmark (unless --resolution is
//                                        given) then install or update the service.
//   Synchronus.exe --apply               Hold a resolution in this console
//                                        until Ctrl+C.
//   Synchronus.exe --status              Show service and current resolution.
//   Synchronus.exe --uninstall           Stop and remove the service, restore the
//                                        registry values it changed.
//   Synchronus.exe --service             Internal: run under the Service
//                                        Control Manager (the installed
//                                        service's ImagePath).
//
// No third-party dependencies: Win32 + ntdll only, statically linked CRT, so
// the Release build is one self-contained .exe.

#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <winver.h>

#pragma comment(lib, "uuid.lib")
#include <intrin.h>
#include <powrprof.h>
#include <winioctl.h>

#include "Gui.h"
#include "Aggregate.h"
#include "Health.h"
#include "Extras.h"

#include <algorithm>
#include <mutex>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <io.h>
#include <numeric>
#include <string>
#include <vector>

extern "C" NTSYSAPI NTSTATUS NTAPI NtQueryTimerResolution(PULONG MinimumResolution, PULONG MaximumResolution, PULONG CurrentResolution);
extern "C" NTSYSAPI NTSTATUS NTAPI NtSetTimerResolution(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);

gui::MeasurePlan gui::MeasurePlanFor(int fidelity) {
    MeasurePlan p;
    int divisor = 1;
    p.passes = 3;
    if (fidelity <= 0) {
        divisor = 64;
        p.passes = 1;
    } else if (fidelity == 1) {
        divisor = 8;
    }
    // High is 150 back-to-back samples and 1500 verification samples.
    // Medium, the default, is one eighth of that. Low is one eighth of
    // medium, with a floor so one missed tick is not the whole run, and a
    // single pass. The 10 rounds match kVerifyRounds in the sweep.
    p.samples = std::max(8, 150 / divisor);
    p.verifySamples = std::max(100, 1500 / divisor);
    const int idleCount = std::max(p.samples / 2, 5);
    const int verifyIdle = std::max(p.verifySamples / 2, 10);
    const double blockMs = p.samples * 1.15 + idleCount * (1.15 + 3.5) + 30.0;
    const double verifyBlockMs = p.verifySamples * 1.15 + verifyIdle * (1.15 + 3.5) + 10 * 30.0;
    constexpr int kCandidates = 101;  // 0.50–0.60 ms at 0.001 ms, inclusive
    p.seconds = static_cast<double>(kCandidates) * p.passes * blockMs / 1000.0 + 6.0 * verifyBlockMs / 1000.0 + 2.0;
    return p;
}

namespace {

constexpr wchar_t kVersion[] = L"4.1.1";
constexpr wchar_t kProduct[] = L"Synchronus";
constexpr wchar_t kCompany[] = L"Lucius & Wayne Systems";
constexpr wchar_t kCompanyUrl[] = L"https://luciuswayne.com";

// Each tool thread sets this to its own feed. A single process-wide pointer
// would mix progress and cancellation when two steps run at once.
thread_local gui::Feed* g_feed = nullptr;

// Console state. The binary is a GUI-subsystem executable; command-line
// invocations attach to the parent console (or allocate one when there is
// none, e.g. after UAC re-launch) before printing anything.
bool g_console = false;
bool g_allocatedConsole = false;
constexpr wchar_t kServiceName[] = L"Synchronus";
constexpr wchar_t kLegacyServiceName[] = L"TimerResolution";
constexpr wchar_t kServiceDisplayName[] = L"Synchronus (timer resolution)";
constexpr wchar_t kServiceDescription[] =
    L"Holds the system timer resolution at the value chosen by Synchronus so "
    L"Sleep()/wait timers fire with the lowest measured latency on this machine.";
constexpr wchar_t kAppRegKey[] = L"SOFTWARE\\Synchronus";
constexpr wchar_t kLegacyAppRegKey[] = L"SOFTWARE\\TimerResolution";
constexpr wchar_t kKernelRegKey[] = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\kernel";
constexpr wchar_t kGlobalFlagName[] = L"GlobalTimerResolutionRequests";
constexpr wchar_t kThreadDpcName[] = L"ThreadDpcEnable";

// The installed service accepts this control and re-reads the profile.
constexpr DWORD kServiceControlProfile = 128;

void HardenRepeatedDriftImpl(const std::wstring& kind);
void RemoveUnusedServicesImpl();
bool ApplyProfileImpl(gui::Profile target, std::wstring& detail);
bool GuardFlag(const wchar_t* name);
int CmdGuard();
void EnsureGuardTask();
std::wstring StartupTarget();
bool ClaimNewestInstall(const std::vector<std::wstring>& args);

// Resolutions are in 100-ns units throughout (10,000 == 1 ms), matching
// NtQuery/NtSetTimerResolution. The kernel reports:
//   MinimumResolution = slowest  (largest period,  e.g. 156250 == 15.625 ms)
//   MaximumResolution = fastest  (smallest period, e.g.   5000 ==  0.5    ms)

// ---------------------------------------------------------------- utilities

double UnitsToMs(ULONG units) { return units / 10000.0; }

std::wstring Format(const wchar_t* fmt, ...) {
    wchar_t buffer[1024];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    return buffer;
}

std::wstring EnvOr(const wchar_t* name, const wchar_t* fallback) {
    wchar_t buffer[MAX_PATH];
    const DWORD len = GetEnvironmentVariableW(name, buffer, _countof(buffer));
    if (len == 0 || len >= _countof(buffer)) return fallback;
    return buffer;
}

std::wstring ProgramDataDir() {
    return EnvOr(L"ProgramData", L"C:\\ProgramData") + L"\\Synchronus";
}

std::wstring LogFilePath() { return ProgramDataDir() + L"\\Synchronus.log"; }

std::wstring Timestamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return Format(L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond);
}

std::string ToUtf8(const std::wstring& text) {
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), needed, nullptr, nullptr);
    return out;
}

// Append a line to the log file. Best-effort: logging must never fail a run
// (the service runs as SYSTEM, interactive runs may lack write access until
// elevated, in which case the console copy still exists).
void LogLine(const std::wstring& line) {
    static std::mutex gate;
    std::lock_guard<std::mutex> lock(gate);
    CreateDirectoryW(ProgramDataDir().c_str(), nullptr);
    HANDLE file = CreateFileW(LogFilePath().c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const std::string entry = ToUtf8(Timestamp()) + "  " + ToUtf8(line) + "\r\n";
    DWORD written = 0;
    WriteFile(file, entry.data(), static_cast<DWORD>(entry.size()), &written, nullptr);
    CloseHandle(file);
}

bool HasConsole(DWORD which) {
    HANDLE h = GetStdHandle(which);
    DWORD mode = 0;
    return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != 0;
}

// Output sent to a file or a pipe, as in  Synchronus.exe --probe > report.txt
bool WriteRedirected(DWORD which, const std::wstring& line) {
    const HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    const DWORD type = GetFileType(h);
    if (type != FILE_TYPE_PIPE && type != FILE_TYPE_DISK) return false;
    const std::string bytes = ToUtf8(line) + "\r\n";
    DWORD wrote = 0;
    return WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) != 0;
}

// Console (when attached) + log + GUI feed. Not used inside the QPC-Sleep-QPC
// window of a sample (I/O would skew timings).
void Out(const std::wstring& line) {
    if (HasConsole(STD_OUTPUT_HANDLE)) {
        fwprintf(stdout, L"%s\n", line.c_str());
        fflush(stdout);
    } else {
        WriteRedirected(STD_OUTPUT_HANDLE, line);
    }
    LogLine(line);
    if (g_feed) g_feed->Log(line);
}

void Err(const std::wstring& line) {
    if (HasConsole(STD_ERROR_HANDLE) || HasConsole(STD_OUTPUT_HANDLE)) {
        fwprintf(stderr, L"%s\n", line.c_str());
        fflush(stderr);
    } else if (!WriteRedirected(STD_ERROR_HANDLE, L"ERROR: " + line)) {
        WriteRedirected(STD_OUTPUT_HANDLE, L"ERROR: " + line);
    }
    LogLine(L"ERROR: " + line);
    if (g_feed) g_feed->Log(L"ERROR: " + line);
}

bool IsAdmin() {
    HANDLE token = nullptr;
    bool admin = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION elevation{};
        DWORD size = 0;
        if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)) {
            admin = elevation.TokenIsElevated != 0;
        }
        CloseHandle(token);
    }
    return admin;
}

std::wstring GetExePath() {
    wchar_t path[MAX_PATH * 2];
    const DWORD len = GetModuleFileNameW(nullptr, path, _countof(path));
    return std::wstring(path, len);
}

std::wstring GetInstallDir() {
    return EnvOr(L"ProgramFiles", L"C:\\Program Files") + L"\\Synchronus";
}

std::wstring GetInstallPath() { return GetInstallDir() + L"\\Synchronus.exe"; }

bool EqualPath(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

// Re-launch ourselves elevated. Returns false if the user declines UAC or
// the launch fails. `extraGuard` adds the internal --elevated flag so a
// still-unelevated child errors out instead of looping on UAC prompts.
bool RelaunchElevated(const std::vector<std::wstring>& args) {
    std::wstring params;
    for (const auto& arg : args) {
        if (!params.empty()) params += L' ';
        params += L'"';
        for (wchar_t c : arg) {
            if (c == L'"') params += L'\\';
            params += c;
        }
        params += L'"';
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    const std::wstring exe = GetExePath();
    sei.lpFile = exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        return false;
    }
    if (sei.hProcess) CloseHandle(sei.hProcess);
    return true;
}

// Arguments for the elevated copy of this invocation (everything after
// argv[0]) plus the anti-loop guard.
std::vector<std::wstring> ElevatedArgs(const std::vector<std::wstring>& args) {
    std::vector<std::wstring> out = args;
    out.emplace_back(L"--elevated");
    return out;
}

// ---------------------------------------------------------------- registry

bool RegSetDword(HKEY root, const wchar_t* key, const wchar_t* name, DWORD value) {
    HKEY handle = nullptr;
    if (RegCreateKeyExW(root, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &handle, nullptr) != ERROR_SUCCESS) return false;
    const LONG rc = RegSetValueExW(handle, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(handle);
    return rc == ERROR_SUCCESS;
}

bool RegGetDword(HKEY root, const wchar_t* key, const wchar_t* name, DWORD& value) {
    DWORD type = 0, size = sizeof(value);
    return RegGetValueW(root, key, name, RRF_RT_REG_DWORD, &type,
                        &value, &size) == ERROR_SUCCESS;
}

bool RegSetString(HKEY root, const wchar_t* key, const wchar_t* name, const std::wstring& value) {
    HKEY handle = nullptr;
    if (RegCreateKeyExW(root, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &handle, nullptr) != ERROR_SUCCESS) return false;
    const LONG rc = RegSetValueExW(handle, name, 0, REG_SZ,
                                   reinterpret_cast<const BYTE*>(value.c_str()),
                                   static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(handle);
    return rc == ERROR_SUCCESS;
}

bool RegGetString(HKEY root, const wchar_t* key, const wchar_t* name, std::wstring& value) {
    wchar_t buf[1024];
    DWORD size = sizeof(buf);
    DWORD type = 0;
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, &type, buf, &size) != ERROR_SUCCESS) return false;
    value = buf;
    return true;
}

bool RegDeleteValueName(HKEY root, const wchar_t* key, const wchar_t* name) {
    HKEY handle = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_SET_VALUE, &handle) != ERROR_SUCCESS) return false;
    const LONG rc = RegDeleteValueW(handle, name);
    RegCloseKey(handle);
    return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
}

bool ContainsI(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle || !*needle) return false;
    const size_t n = wcslen(needle);
    for (const wchar_t* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] && towlower(p[i]) == towlower(needle[i])) ++i;
        if (i == n) return true;
    }
    return false;
}

std::wstring GuidBare(const GUID& g) {
    wchar_t buf[64] = {};
    StringFromGUID2(g, buf, _countof(buf));
    std::wstring s = buf;
    if (s.size() >= 2 && s.front() == L'{') s = s.substr(1, s.size() - 2);
    return s;
}

DWORD RunHiddenWait(const std::wstring& exe, const std::wstring& args, DWORD timeoutMs) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return GetLastError() ? GetLastError() : 1;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 1;
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        code = WAIT_TIMEOUT;
    } else {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code;
}

DWORD RunHidden(const std::wstring& exe, const std::wstring& args) { return RunHiddenWait(exe, args, 20000); }

std::wstring PowerShellExe() {
    return EnvOr(L"SystemRoot", L"C:\\Windows") + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
}

DWORD RunPowerShell(const std::wstring& command, DWORD timeoutMs = 40000) {
    return RunHiddenWait(PowerShellExe(), L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" + command + L"\"",
                         timeoutMs);
}

std::wstring System32(const wchar_t* name) {
    wchar_t dir[MAX_PATH] = {};
    GetSystemDirectoryW(dir, _countof(dir));
    return std::wstring(dir) + L"\\" + name;
}

DWORD PowerCfg(const std::wstring& args) { return RunHidden(System32(L"powercfg.exe"), args); }

// ---------------------------------------------------------------- timer core

bool QueryResolutions(ULONG& slowest, ULONG& fastest, ULONG& current) {
    return NtQueryTimerResolution(&slowest, &fastest, &current) == 0;
}

// Exempt this process from EcoQoS timer-resolution throttling (the trick the
// original SetTimerResolution used) so Windows does not silently ignore a
// background process's resolution request. No-op on Windows 7-era kernels
// where SetProcessInformation does not exist.
void DisablePowerThrottling() {
    using SetProcessInformationFn = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (!kernel32) return;
    auto fn = reinterpret_cast<SetProcessInformationFn>(
        reinterpret_cast<void*>(GetProcAddress(kernel32, "SetProcessInformation")));
    if (!fn) return;
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0;
    fn(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

// Measurement priority. REALTIME (what the reference MeasureSleep used) keeps
// scheduler noise from other threads out of the numbers; Windows silently
// downgrades it to HIGH when the caller is not elevated. The sampling thread
// sleeps >99% of the time, so it cannot starve anything.
std::wstring RaiseBenchmarkPriority() {
    SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    switch (GetPriorityClass(GetCurrentProcess())) {
        case REALTIME_PRIORITY_CLASS: return L"realtime";
        case HIGH_PRIORITY_CLASS: return L"high (run elevated for realtime)";
        default: return L"normal";
    }
}

// ------------------------------------------------------------- measurement
//
// Why the sweep looks the way it does (see the research linked in README):
//
// Sleep(1) is woken by the clock interrupt: it returns on the first tick at
// which the kernel's tick-quantised clock has advanced >= 1 ms. With period R
// that is the k-th tick where k*R >= 1 ms, so the overshoot is ~k*R - 1 ms.
// At exactly R = 0.5000 ms, 2*R == 1 ms is a tie that is decided by
// interrupt-latency jitter, so Sleep(1) randomly takes 2 ticks (~1.00 ms) or
// 3 ticks (~1.50 ms): the "0.5 ms is worse than 0.507 ms" effect. Just above
// the tie, 2 ticks always suffice and the overshoot is a tiny 2*R - 1. Where
// the tie stops biting is system-dependent (0.502 ms on the author's desktop,
// 0.600 ms on a laptop), hence a dense 0.001 ms sweep of 0.50-0.60 ms, a
// per-candidate "missed tick" rate, and a safety margin above the boundary.

struct Stats {
    size_t n = 0;
    double median = 0;   // ms over the requested 1.000 ms
    double mean = 0;     // winsorised at median + 2.5 ticks (hiccup-proof, flip-sensitive)
    double stdev = 0;    // likewise
    double p1 = 0;
    double p95 = 0;
    double p99 = 0;
    double max = 0;
    size_t late = 0;     // samples > median + R/2: Sleep(1) missed its tick
    double latePct = 0;
    double score = 0;    // mean + stdev, the reference metric (avg + STDEV)
    bool clean = false;  // unimodal (p99 - p1 < R/2) and latePct within limit
};

double Percentile(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0;
    size_t idx = static_cast<size_t>(std::ceil(q * static_cast<double>(sorted.size())));
    if (idx == 0) idx = 1;
    if (idx > sorted.size()) idx = sorted.size();
    return sorted[idx - 1];
}

Stats ComputeStats(const std::vector<double>& samples, ULONG resolutionUnits,
                   double cleanLatePctLimit, size_t minSamples) {
    Stats s;
    s.n = samples.size();
    if (s.n < 2) return s;
    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    s.median = Percentile(sorted, 0.5);
    s.p1 = Percentile(sorted, 0.01);
    s.p95 = Percentile(sorted, 0.95);
    s.p99 = Percentile(sorted, 0.99);
    s.max = sorted.back();
    const double tick = UnitsToMs(resolutionUnits);
    const double halfTick = tick / 2.0;
    // A missed tick costs exactly one extra tick; anything far beyond that is
    // an unrelated hiccup (DPC storm, page fault). Clip hiccups so one 15 ms
    // stall cannot decide the ranking, but keep every missed tick at full
    // weight: the flip *rate* is what we are optimising against.
    const double cap = s.median + 2.5 * tick;
    double sum = 0;
    for (double v : sorted) sum += std::min(v, cap);
    s.mean = sum / static_cast<double>(s.n);
    double variance = 0;
    for (double v : sorted) {
        const double w = std::min(v, cap);
        variance += (w - s.mean) * (w - s.mean);
        if (v > s.median + halfTick) ++s.late;
    }
    s.stdev = std::sqrt(variance / static_cast<double>(s.n - 1));
    s.latePct = 100.0 * static_cast<double>(s.late) / static_cast<double>(s.n);
    s.score = s.mean + s.stdev;
    s.clean = s.n >= minSamples && (s.p99 - s.p1) < halfTick && s.latePct <= cleanLatePctLimit;
    return s;
}

enum class SampleStatus { Ok, Interference, Failed };

struct Candidate {
    ULONG requested = 0;        // grid value we ask for (what gets installed)
    ULONG actual = 0;           // what the kernel is really running (NtQuery, after warm-up)
    // Two tick-aligned call patterns, both real-world:
    //  loop: back-to-back Sleep(1) - a frame limiter's "while (early) Sleep(1)"
    //        inner loop; the core idles ~1 ms between calls.
    //  idle: Sleep(1) after a 2-5 ms idle - the reference MeasureSleep pattern;
    //        the core reaches deeper C-states, so wake-up latency is larger.
    std::vector<double> loop;
    std::vector<double> idle;
    size_t dropped = 0;         // samples discarded: clock changed under us mid-run
    ULONG interferer = 0;       // another process held this finer resolution
    int skippedPasses = 0;
    Stats loopStats;
    Stats idleStats;
    double score = 0;           // (loop + idle) / 2
    bool clean = false;         // both patterns clean
    bool HasData() const { return !loop.empty() && !idle.empty(); }
    size_t Samples() const { return loop.size() + idle.size(); }
};

void Progress(const std::wstring& text);

bool FeedCancelled() { return g_feed && g_feed->Cancelled(); }

gui::StatsView ViewOf(const Stats& s) {
    gui::StatsView v;
    v.n = static_cast<unsigned>(s.n);
    v.median = s.median;
    v.mean = s.mean;
    v.stdev = s.stdev;
    v.p99 = s.p99;
    v.latePct = s.latePct;
    v.score = s.score;
    return v;
}

gui::CandidateView ViewOf(const Candidate& c) {
    gui::CandidateView v;
    v.requested = c.requested;
    v.hasData = c.HasData();
    v.skippedPasses = c.skippedPasses;
    v.interferer = c.interferer;
    v.loop = ViewOf(c.loopStats);
    v.idle = ViewOf(c.idleStats);
    v.score = c.score;
    v.clean = c.clean;
    return v;
}

void PublishSweep(const std::vector<Candidate>& sweep, int activeIdx, int bestIdx = -1,
                  int boundaryIdx = -1, int targetIdx = -1, unsigned margin = 0,
                  const std::vector<double>* smooth = nullptr, int pass = 0, int passes = 0,
                  int passPos = 0) {
    if (!g_feed) return;
    gui::SweepView view;
    view.items.reserve(sweep.size());
    for (const auto& c : sweep) view.items.push_back(ViewOf(c));
    if (smooth) view.smooth = *smooth;
    view.bestIdx = bestIdx;
    view.boundaryIdx = boundaryIdx;
    view.targetIdx = targetIdx;
    view.margin = margin;
    view.pass = pass;
    view.passes = passes;
    view.passPos = passPos;
    g_feed->Sweep(view, activeIdx);
}

void PublishVerify(const std::vector<Candidate>& verify, int active, unsigned target) {
    if (!g_feed) return;
    std::vector<gui::CandidateView> v;
    v.reserve(verify.size());
    for (const auto& c : verify) v.push_back(ViewOf(c));
    g_feed->Verify(v, active, target);
}

void ReportPhase(const std::wstring& title, const std::wstring& detail) {
    if (g_feed) g_feed->Phase(title, detail);
}

void Narrate(const std::wstring& title, const std::wstring& body) {
    if (g_feed) g_feed->Narrate(title, body);
}

void PublishPpm(const std::vector<gui::PpmStepView>& steps) {
    if (!g_feed) return;
    g_feed->Ppm(steps);
    if (steps.empty()) return;
    int done = 0;
    int active = -1;
    for (size_t i = 0; i < steps.size(); ++i) {
        if (steps[i].status == 2 || steps[i].status == 3) ++done;
        else if (steps[i].status == 1) active = static_cast<int>(i);
    }
    double frac = static_cast<double>(done) / static_cast<double>(steps.size());
    if (active >= 0) frac = (static_cast<double>(done) + 0.35) / static_cast<double>(steps.size());
    g_feed->Progress(frac, 0, 0);
}

thread_local bool g_ppmDwell = true;

void Dwell(DWORD ms) {
    if (!ms || !g_ppmDwell) return;
    const ULONGLONG until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        if (FeedCancelled()) return;
        Sleep(40);
    }
}

void ReportProgress(double fraction, double elapsedS, double remainingS, const std::wstring& text) {
    if (g_feed) g_feed->Progress(fraction, elapsedS, remainingS);
    Progress(text);
}

// Time one Sleep(1); returns the overshoot in ms, or false if the system
// resolution was not `expected` afterwards (someone changed the clock).
bool TimeOneSleep(const LARGE_INTEGER& freq, ULONG expected, double& overshoot, bool idle = false) {
    LARGE_INTEGER start{}, end{};
    QueryPerformanceCounter(&start);
    Sleep(1);
    QueryPerformanceCounter(&end);
    overshoot = static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 /
                    static_cast<double>(freq.QuadPart) - 1.0;
    bool ok = true;
    if (expected != 0) {
        ULONG slowest = 0, fastest = 0, current = 0;
        ok = QueryResolutions(slowest, fastest, current) && current == expected;
    }
    if (ok && g_feed) g_feed->Sample(expected, overshoot, idle);
    return ok;
}

// Request `c.requested`, take `loopCount` back-to-back samples and
// `idleCount` idle-gap samples, release. `preexisting` is the system
// resolution before we asked for anything; if the clock still runs at a
// finer value than ours after warm-up, another process owns it and the
// candidate cannot be measured right now.
SampleStatus MeasureBlock(Candidate& c, int loopCount, int idleCount, ULONG preexisting) {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);

    ULONG returned = 0;
    if (NtSetTimerResolution(c.requested, TRUE, &returned) != 0) return SampleStatus::Failed;
    auto release = [&] {
        ULONG ignored = 0;
        NtSetTimerResolution(c.requested, FALSE, &ignored);
    };

    // Warm-up: the clock is being re-programmed; the first ticks are not
    // steady ("unexpected results without a delay" in the reference script).
    for (int i = 0; i < 5; ++i) Sleep(1);
    Sleep(20);

    // What is the clock really doing now? NtSetTimerResolution's own return
    // value is not trustworthy for this on current kernels (it can report a
    // stale or global value), so ask.
    ULONG slowest = 0, fastest = 0, current = 0;
    if (!QueryResolutions(slowest, fastest, current)) {
        release();
        return SampleStatus::Failed;
    }
    if (current != c.requested) {
        release();
        if (current < c.requested) {
            c.interferer = current;
            return SampleStatus::Interference;
        }
        return SampleStatus::Failed;  // our request did not take effect
    }
    c.actual = current;
    (void)preexisting;

    double v = 0;
    c.loop.reserve(c.loop.size() + static_cast<size_t>(loopCount));
    for (int i = 0; i < loopCount; ++i) {
        if (FeedCancelled()) {
            release();
            return SampleStatus::Failed;
        }
        if (TimeOneSleep(freq, c.requested, v, false)) c.loop.push_back(v);
        else ++c.dropped;
    }
    c.idle.reserve(c.idle.size() + static_cast<size_t>(idleCount));
    for (int i = 0; i < idleCount; ++i) {
        if (FeedCancelled()) {
            release();
            return SampleStatus::Failed;
        }
        // Sleep() returns on a clock tick, so the sample still starts just
        // after a tick; cycling 2-5 ms varies how deep the core idles.
        Sleep(static_cast<DWORD>(2 + (i & 3)));
        if (TimeOneSleep(freq, c.requested, v, true)) c.idle.push_back(v);
        else ++c.dropped;
    }

    release();
    return SampleStatus::Ok;
}

void ComputeCandidateStats(Candidate& c, double cleanLatePctLimit, size_t minLoopSamples) {
    const ULONG res = c.actual ? c.actual : c.requested;
    c.loopStats = ComputeStats(c.loop, res, cleanLatePctLimit, minLoopSamples);
    c.idleStats = ComputeStats(c.idle, res, cleanLatePctLimit, std::max<size_t>(minLoopSamples / 2, 2));
    c.score = (c.loopStats.score + c.idleStats.score) / 2.0;
    c.clean = c.loopStats.clean && c.idleStats.clean;
}

bool IsConsole(FILE* stream) {
    DWORD mode = 0;
    return GetConsoleMode(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stream))), &mode) != 0;
}

// Console-only progress line (overwritten in place, never logged).
void Progress(const std::wstring& text) {
    static const bool console = IsConsole(stdout);
    if (!console) return;
    fwprintf(stdout, L"\r%-78.78s", text.c_str());
    fflush(stdout);
}

void ProgressEnd() {
    static const bool console = IsConsole(stdout);
    if (!console) return;
    fwprintf(stdout, L"\r%-78s\r", L"");
    fflush(stdout);
}

std::wstring FormatDuration(double seconds) {
    const int total = static_cast<int>(seconds + 0.5);
    return Format(L"%d:%02d", total / 60, total % 60);
}

// One table row. `note` is free text (best / boundary / selected).
void PrintRow(const Candidate& c, const std::wstring& note) {
    if (!c.HasData()) {
        Out(Format(L"  %8.4f  %6s  %s", UnitsToMs(c.requested), L"-",
                   c.interferer ? Format(L"skipped: another process held %.4f ms", UnitsToMs(c.interferer)).c_str()
                                : L"skipped"));
        return;
    }
    const Stats& l = c.loopStats;
    const Stats& d = c.idleStats;
    Out(Format(L"  %8.4f  %6lu  %+8.4f  %+8.4f  %6.4f  %5.1f%%  | %+8.4f  %5.1f%%  |  %6.4f  %s",
               UnitsToMs(c.requested), static_cast<unsigned long>(c.Samples()), l.median, l.mean, l.stdev,
               l.latePct, d.mean, d.latePct, c.score, note.c_str()));
}

void PrintTableHeader() {
    Out(L"            back-to-back Sleep(1) loop ------------------  after 2-5 ms idle --");
    Out(L"  res (ms)       n    median      mean   stdev  late%  |     mean  late%  |   score");
}

// ---------------------------------------------------------------- service

bool WaitForServiceState(SC_HANDLE svc, DWORD wanted, DWORD timeoutMs);

bool ServiceExistsNamed(const wchar_t* name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    const bool exists = svc != nullptr;
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return exists;
}

bool ServiceExists() { return ServiceExistsNamed(kServiceName) || ServiceExistsNamed(kLegacyServiceName); }

bool StopServiceNamed(const wchar_t* name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return true;
    }
    SERVICE_STATUS status{};
    ControlService(svc, SERVICE_CONTROL_STOP, &status);
    const bool ok = WaitForServiceState(svc, SERVICE_STOPPED, 15000);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

bool DeleteServiceNamed(const wchar_t* name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, name, DELETE | SERVICE_QUERY_STATUS | SERVICE_STOP);
    if (!svc) {
        CloseServiceHandle(scm);
        return true;
    }
    SERVICE_STATUS status{};
    ControlService(svc, SERVICE_CONTROL_STOP, &status);
    WaitForServiceState(svc, SERVICE_STOPPED, 8000);
    const bool ok = DeleteService(svc) != 0 || GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

// Returns: 0 = not installed, 1 = running, 2 = stopped/other.
int ServiceState() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 0;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS);
    if (!svc) svc = OpenServiceW(scm, kLegacyServiceName, SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return 0;
    }
    SERVICE_STATUS_PROCESS status{};
    DWORD needed = 0;
    int state = 2;
    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
                             reinterpret_cast<BYTE*>(&status), sizeof(status), &needed) &&
        status.dwCurrentState == SERVICE_RUNNING) {
        state = 1;
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return state;
}

bool WaitForServiceState(SC_HANDLE svc, DWORD wanted, DWORD timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    do {
        SERVICE_STATUS_PROCESS status{};
        DWORD needed = 0;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
                                  reinterpret_cast<BYTE*>(&status), sizeof(status), &needed)) {
            return false;
        }
        if (status.dwCurrentState == wanted) return true;
        Sleep(200);
    } while (GetTickCount64() < deadline);
    return false;
}

bool StopInstalledService() {
    const bool a = StopServiceNamed(kServiceName);
    const bool b = StopServiceNamed(kLegacyServiceName);
    return a && b;
}

bool StartServiceNamed(const wchar_t* name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    const BOOL started = StartServiceW(svc, 0, nullptr);
    const DWORD rc = GetLastError();
    bool ok = started || rc == ERROR_SERVICE_ALREADY_RUNNING;
    if (ok) ok = WaitForServiceState(svc, SERVICE_RUNNING, 15000);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

// ---- service process side (runs as SYSTEM under the SCM) ----

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
HANDLE g_stopEvent = nullptr;
HANDLE g_profileEvent = nullptr;
ULONG g_serviceResolution = 0;

void ReportServiceStatus(DWORD state, DWORD exitCode = 0) {
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted =
        (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    status.dwWin32ExitCode = exitCode;
    status.dwCheckPoint = (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) ? 1 : 0;
    status.dwWaitHint = 5000;
    if (g_statusHandle) SetServiceStatus(g_statusHandle, &status);
}

DWORD WINAPI ServiceCtrlHandler(DWORD control, DWORD, LPVOID, LPVOID) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportServiceStatus(SERVICE_STOP_PENDING);
            if (g_stopEvent) SetEvent(g_stopEvent);
            return NO_ERROR;
        case kServiceControlProfile:
            if (g_profileEvent) SetEvent(g_profileEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) return;
    ReportServiceStatus(SERVICE_START_PENDING);
    LogLine(L"service: starting");

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_profileEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Resolution chosen at install time; fall back to the fastest the
    // kernel offers if the value is missing/corrupt.
    DWORD desired = 0;
    ULONG slowest = 0, fastest = 0, current = 0;
    QueryResolutions(slowest, fastest, current);
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", desired) && desired != 0) {
        g_serviceResolution = desired;
    } else if (RegGetDword(HKEY_LOCAL_MACHINE, kLegacyAppRegKey, L"DesiredResolution", desired) && desired != 0) {
        g_serviceResolution = desired;
    } else {
        g_serviceResolution = fastest;
    }
    DWORD pinned = 0;
    RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ResolutionPinned", pinned);
    bool fromAggregate = false;
    if (!pinned) {
        const AggregateHold hold = AggregateHoldPick(ProgramDataDir());
        if (hold.requested && hold.requested != g_serviceResolution) {
            LogLine(Format(L"service: %u runs saved; timer set to %.4f ms, the lowest aggregate score (saved %.4f ms)",
                           hold.runs, UnitsToMs(hold.requested), UnitsToMs(g_serviceResolution)));
            g_serviceResolution = hold.requested;
            fromAggregate = true;
        }
    }
    if (g_serviceResolution < fastest) g_serviceResolution = fastest;
    if (slowest != 0 && g_serviceResolution > slowest) g_serviceResolution = slowest;
    if (fromAggregate) RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", g_serviceResolution);

    DisablePowerThrottling();

    // NtSetTimerResolution's returned "current" value is unreliable on
    // recent kernels (it reports stale or system-wide values), so never
    // adopt it; read back what the kernel is really using with
    // NtQueryTimerResolution instead.
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"AppliedResolution", 0);
    ULONG ignored = 0;
    // The Balanced profile leaves the timer to Windows. The service stays running and
    // takes the request up again the moment Performance is selected.
    bool holding = false;
    if (gui::ActiveProfile() == gui::Profile::Balanced) {
        LogLine(L"service: the Balanced profile is active; the timer is left to Windows");
    } else if (gui::LowPower()) {
        LogLine(L"service: low power is selected; the timer is left to Windows");
    } else {
        if (NtSetTimerResolution(g_serviceResolution, TRUE, &ignored) != 0) {
            LogLine(L"service: NtSetTimerResolution failed");
            ReportServiceStatus(SERVICE_STOPPED, 1);
            return;
        }
        holding = true;
    }
    Sleep(5);
    QueryResolutions(slowest, fastest, current);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"AppliedResolution", current);
    if (holding) {
        LogLine(Format(L"service: holding resolution %lu (%.4f ms); kernel reports %.4f ms", g_serviceResolution,
                       UnitsToMs(g_serviceResolution), UnitsToMs(current)));
    }
    ReportServiceStatus(SERVICE_RUNNING);

    // Hold the request for the life of the process. Re-assert every 30 s:
    // cheap insurance against anything releasing/altering the effective
    // resolution, and it refreshes the AppliedResolution heartbeat that
    // --status and the installer poll. A profile change wakes the loop early.
    const HANDLE waits[2] = {g_stopEvent, g_profileEvent};
    for (;;) {
        const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, 30000);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) break;
        const bool balanced = gui::ActiveProfile() == gui::Profile::Balanced;
        const bool low = gui::LowPower();
        const bool want = !balanced && !low;
        if (want) {
            NtSetTimerResolution(g_serviceResolution, TRUE, &ignored);
            if (!holding) LogLine(L"service: high performance; holding the timer again");
        } else if (holding) {
            NtSetTimerResolution(g_serviceResolution, FALSE, &ignored);
            LogLine(low && !balanced ? L"service: low power; timer released" : L"service: Balanced profile; timer released");
        }
        holding = want;
        Sleep(5);
        QueryResolutions(slowest, fastest, current);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"AppliedResolution", current);
    }

    if (holding) NtSetTimerResolution(g_serviceResolution, FALSE, &ignored);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"AppliedResolution", 0);
    LogLine(L"service: stopped, resolution released");
    ReportServiceStatus(SERVICE_STOPPED);
}

bool RunServiceDispatcher() {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kServiceName), ServiceMain},
        {nullptr, nullptr},
    };
    return StartServiceCtrlDispatcherW(table) != 0;
}

// ---- install / uninstall ----

// Install (or update) the service to hold `desired` (100-ns units).
// Caller must be elevated. Returns true only if the service is RUNNING and
// has confirmed (via the AppliedResolution registry heartbeat) that it is
// holding the requested resolution.
bool InstallService(ULONG desired, bool userPin = false) {
    const ULONG requested = desired;
    if (!userPin) {
        const unsigned next = ResolutionToHold(ProgramDataDir(), desired, false);
        if (next) desired = next;
    }
    if (requested && desired != requested) {
        Out(Format(L"More than one run is saved. Setting the timer to %.4f ms, the lowest aggregate score, "
                   L"instead of %.4f ms.",
                   UnitsToMs(desired), UnitsToMs(requested)));
    }
    ReportPhase(L"INSTALL", Format(L"holding %.4f ms from every boot", UnitsToMs(desired)));
    Narrate(L"Installing the auto-start service",
            Format(L"Registers a Windows service that requests %.4f ms at every boot. "
                   L"GlobalTimerResolutionRequests is set so other processes use the tighter Sleep/wait "
                   L"timers after the next restart.",
                   UnitsToMs(desired)));

    const std::wstring exePath = GetExePath();
    const std::wstring installDir = GetInstallDir();
    const std::wstring installPath = GetInstallPath();

    // Stop any previous instance before touching its binary/config.
    if (ServiceExists()) {
        Out(L"Stopping previously installed service...");
        StopInstalledService();
    }
    if (ServiceExistsNamed(kLegacyServiceName)) {
        Out(L"Removing the previous TimerResolution service (now Synchronus)...");
        DeleteServiceNamed(kLegacyServiceName);
    }

    // Copy ourselves to a permanent home: a service must never point into
    // Downloads/Desktop/temp where the .exe can be moved or deleted.
    if (!EqualPath(exePath, installPath)) {
        CreateDirectoryW(installDir.c_str(), nullptr);
        Out(Format(L"Copying executable to %s", installPath.c_str()));
        if (!CopyFileW(exePath.c_str(), installPath.c_str(), FALSE)) {
            Err(Format(L"CopyFile failed (error %lu). Is the old service still running?", GetLastError()));
            return false;
        }
    }

    // Persist the choice (the service reads DesiredResolution at start).
    // A pin stays put. A measured choice can move to the aggregate lowest score.
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ResolutionPinned", userPin ? 1 : 0);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", desired);
    RegSetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"InstallPath", installPath);

    // Make the request effective system-wide, not just inside the service
    // process (Windows 11 / Server 2022+; read by the kernel at boot).
    // Remember the prior state so --uninstall can restore it exactly.
    DWORD previous = 0;
    const bool hadPrevious =
        RegGetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kGlobalFlagName, previous);
    DWORD alreadyRecorded = 0;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagSaved", alreadyRecorded)) {
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagSaved", 1);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagHadValue", hadPrevious ? 1 : 0);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagPrevious", hadPrevious ? previous : 0);
    }
    if (!hadPrevious || previous != 1) {
        RegSetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kGlobalFlagName, 1);
        Out(L"Set GlobalTimerResolutionRequests=1 (system-wide requests; "
            L"takes full effect after the next reboot).");
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        Err(L"OpenSCManager failed.");
        return false;
    }
    const std::wstring imagePath = L"\"" + installPath + L"\" --service";
    SC_HANDLE svc = CreateServiceW(
        scm, kServiceName, kServiceDisplayName, SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        imagePath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!svc && GetLastError() == ERROR_SERVICE_EXISTS) {
        svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
        if (svc) {
            ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                                 SERVICE_ERROR_NORMAL, imagePath.c_str(), nullptr,
                                 nullptr, nullptr, nullptr, nullptr, kServiceDisplayName);
        }
    }
    if (!svc) {
        Err(Format(L"CreateService failed (error %lu).", GetLastError()));
        CloseServiceHandle(scm);
        return false;
    }

    SERVICE_DESCRIPTIONW description{const_cast<LPWSTR>(kServiceDescription)};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &description);

    // Restart automatically if the service process ever dies.
    SC_ACTION actions[] = {
        {SC_ACTION_RESTART, 5000},
        {SC_ACTION_RESTART, 5000},
        {SC_ACTION_RESTART, 60000},
    };
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = 86400;
    failure.cActions = _countof(actions);
    failure.lpsaActions = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);

    bool ok = true;
    Out(L"Starting service...");
    if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        Err(Format(L"StartService failed (error %lu).", GetLastError()));
        ok = false;
    } else if (!WaitForServiceState(svc, SERVICE_RUNNING, 15000)) {
        Err(L"Service did not reach RUNNING state.");
        ok = false;
    }

    // Confirm the kernel really runs at the requested resolution (or finer,
    // if some other process currently asks for even more).
    if (ok && gui::ActiveProfile() == gui::Profile::Balanced) {
        Out(L"The Balanced profile is active, so the service is installed and waiting. It holds the timer "
            L"when Performance is selected.");
    } else if (ok) {
        DWORD applied = 0;
        bool confirmed = false;
        const ULONGLONG deadline = GetTickCount64() + 10000;
        while (GetTickCount64() < deadline) {
            if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"AppliedResolution", applied) && applied != 0 &&
                applied <= desired) {
                confirmed = true;
                break;
            }
            Sleep(200);
        }
        if (!confirmed) {
            Err(Format(L"Service is running but the kernel reports %.4f ms instead of %.4f ms (see the log).",
                       UnitsToMs(applied), UnitsToMs(desired)));
            ok = false;
        } else if (applied != desired) {
            Out(Format(L"Note: the kernel currently reports %.4f ms because another process asks for an even "
                       L"finer resolution; the service's %.4f ms request is in place.",
                       UnitsToMs(applied), UnitsToMs(desired)));
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

// ---- PPM (processor power management) ------------------------------------
//
// PC-Tuning (amitxv / valleyofdoom): ntoskrnl schedules periodic DPCs to
// re-evaluate P-states and parked cores. With a *static* CPU frequency and
// core parking off those checks are noise, so raising PERFCHECK to 5000 ms
// (the maximum) drops them by orders of magnitude. On a turbo/PBO CPU the
// same change delays boost, so we only recommend it when frequency does not
// actually scale.

struct ProcessorPowerInformation {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
};

const GUID kSubProcessor = {0x54533251, 0x82be, 0x4824, {0x96, 0xc1, 0x47, 0xb6, 0x0b, 0x74, 0x0d, 0x00}};
const GUID kSubPciExpress = {0x501a4d13, 0x42af, 0x4429, {0x9f, 0xd1, 0xa8, 0x21, 0xf2, 0xbb, 0x0b, 0x89}};
const GUID kSubDisk = {0x0012ee47, 0x9041, 0x4b5d, {0x9b, 0x77, 0x53, 0x5f, 0xba, 0x8b, 0x14, 0x42}};
const GUID kSubUsb = {0x2a737441, 0x1930, 0x4402, {0x8d, 0x77, 0xb2, 0xbe, 0xbb, 0xa3, 0x08, 0xa3}};

struct PpmTweak {
    const wchar_t* alias;
    const wchar_t* title;
    const wchar_t* unit;
    const wchar_t* why;
    DWORD target;
    DWORD dwellMs;
    GUID setting;
    GUID subgroup = kSubProcessor;
};

const PpmTweak kPpmTweaks[] = {
    {L"CPMINCORES", L"core parking min cores", L"%",
     L"Windows parks idle cores to save power. Unparking them later costs a DPC and a cache-cold wake. "
     L"Forcing 100% min cores keeps every logical processor live so a frame or note never waits on a parked core.",
     100, 1800, {0x0cc5b647, 0xc1df, 0x4637, {0x89, 0x1a, 0xde, 0xc3, 0x5c, 0x31, 0x85, 0x83}}},
    {L"CPMAXCORES", L"core parking max cores", L"%",
     L"The matching ceiling. 100% means Windows is not allowed to park any core, even under a light load.",
     100, 1600, {0xea062031, 0x0e34, 0x4ff1, {0x9b, 0x6d, 0xeb, 0x10, 0x59, 0x33, 0x40, 0x28}}},
    {L"CPMINCORES1", L"core parking min cores (class 1)", L"%",
     L"The same parking floor for efficiency-class cores (E-cores on hybrid CPUs). Pinning them too means the "
     L"scheduler will not hide half the package behind a park DPC.",
     100, 1600, {0x0cc5b647, 0xc1df, 0x4637, {0x89, 0x1a, 0xde, 0xc3, 0x5c, 0x31, 0x85, 0x84}}},
    {L"CPMAXCORES1", L"core parking max cores (class 1)", L"%",
     L"Ceiling for class-1 cores. Written even on non-hybrid CPUs; Windows ignores it if the class does not exist.",
     100, 1600, {0xea062031, 0x0e34, 0x4ff1, {0x9b, 0x6d, 0xeb, 0x10, 0x59, 0x33, 0x40, 0x29}}},
    {L"PERFCHECK", L"performance time check interval", L"ms",
     L"ntoskrnl schedules a periodic DPC to re-evaluate P-states and parked cores. Default is ~15 ms \u2014 "
     L"hundreds of extra kernel wake-ups a second. On a locked multiplier those checks cannot change frequency, "
     L"so stretching this to 5000 ms (the maximum) removes that background noise.",
     5000, 2200, {0x4d2b0152, 0x7d5c, 0x498b, {0x88, 0xe2, 0x34, 0x34, 0x53, 0x92, 0xa2, 0xc5}}},
    {L"IDLEDEMOTE", L"idle demote threshold", L"%",
     L"How idle the CPU must be before Windows drops a P-state. 95% means it only down-clocks when the package "
     L"is almost completely unused, so a brief lull in a game cannot yank frequency down under you.",
     95, 1600, {0x4b92d758, 0x5a24, 0x4851, {0xa4, 0x70, 0x81, 0x5d, 0x78, 0xae, 0xe1, 0x19}}},
    {L"IDLEPROMOTE", L"idle promote threshold", L"%",
     L"The matching climb-back threshold. Paired with demote at 95%, the idle governor stops fidgeting and "
     L"leaves a static clock alone.",
     95, 1600, {0x7b224883, 0xb3cc, 0x4d79, {0x81, 0x9f, 0x83, 0x74, 0x15, 0x2c, 0xbe, 0x7c}}},
    {L"PERFAUTONOMOUS", L"processor autonomous mode", L"",
     L"Autonomous / CPPC2 lets the CPU hardware pick its own P-states. Disabling it puts the OS in charge, "
     L"which is what we want once frequency is locked \u2014 hardware boost logic has nothing useful to do.",
     0, 1600, {0x8baa4a8a, 0x14c6, 0x4451, {0x8e, 0x8b, 0x14, 0xbd, 0xbd, 0x19, 0x75, 0x37}}},
    {L"PROCTHROTTLEMIN", L"minimum processor state", L"%",
     L"The floor of the Windows P-state range. 100% tells the kernel not to throttle below the current "
     L"multiplier, so SpeedStep cannot sneak the clock down between loads.",
     100, 1600, {0x893dee8e, 0x2bef, 0x41e0, {0x89, 0xc6, 0xb5, 0x5d, 0x09, 0x29, 0x96, 0x4c}}},
    {L"PROCTHROTTLEMAX", L"maximum processor state", L"%",
     L"The ceiling of that range. Held at 100% so nothing in the power plan can cap the locked multiplier.",
     100, 1600, {0xbc5038f7, 0x23e0, 0x4960, {0x96, 0xda, 0x33, 0xab, 0xaf, 0x59, 0x35, 0xec}}},
    {L"PROCTHROTTLEMIN1", L"minimum processor state (class 1)", L"%",
     L"P-state floor for efficiency-class cores. Same 100% pin so hybrid packages cannot park E-cores in a slow bin.",
     100, 1500, {0x893dee8e, 0x2bef, 0x41e0, {0x89, 0xc6, 0xb5, 0x5d, 0x09, 0x29, 0x96, 0x4d}}},
    {L"PROCTHROTTLEMAX1", L"maximum processor state (class 1)", L"%",
     L"P-state ceiling for class-1 cores. Written on every machine; ignored if the class is absent.",
     100, 1500, {0xbc5038f7, 0x23e0, 0x4960, {0x96, 0xda, 0x33, 0xab, 0xaf, 0x59, 0x35, 0xed}}},
    {L"PERFBOOSTPOL", L"processor performance boost policy", L"%",
     L"How aggressively Windows asks for turbo/boost. 100% is opportunistic max \u2014 on a locked multiplier this "
     L"is a no-op, on a boosting CPU it prefers the high bin when work appears.",
     100, 1600, {0x45bcc044, 0xd885, 0x43e2, {0x86, 0x05, 0xee, 0x0e, 0xc6, 0xe9, 0x6b, 0x59}}},
    {L"PERFBOOSTMODE", L"processor performance boost mode", L"",
     L"0 = disabled. On a locked multiplier the OS boost governor has nothing to do; leaving it on still "
     L"wakes a periodic DPC. Off is the static-clock setting from the tuning guide.",
     0, 1600, {0xbe337238, 0x0d82, 0x4146, {0xa9, 0x60, 0x4f, 0x37, 0x49, 0xd4, 0x70, 0xc7}}},
    {L"PERFEPP", L"energy performance preference", L"%",
     L"0 = performance, 100 = energy. Pinning 0 tells CPPC to prefer clocks over joules, which is what a gaming "
     L"pass wants.",
     0, 1500, {0x36687f9e, 0xe3a5, 0x4dbf, {0xb1, 0xdc, 0x15, 0xeb, 0x38, 0x1c, 0xdc, 0x86}}},
    {L"PERFEPP1", L"energy performance preference (class 1)", L"%",
     L"The same 0% (performance) bias for efficiency-class cores.",
     0, 1500, {0x36687f9e, 0xe3a5, 0x4dbf, {0xb1, 0xdc, 0x15, 0xeb, 0x38, 0x1c, 0xdc, 0x87}}},
    {L"LATENCYHINTPERF", L"latency hint processor performance", L"%",
     L"When a multimedia/game latency hint fires, jump to this P-state immediately instead of ramping. 100% "
     L"means a frame start does not wait for the governor.",
     100, 1500, {0x619b7505, 0x003b, 0x4e82, {0xb7, 0xa6, 0x4d, 0xd2, 0x9c, 0x30, 0x09, 0x71}}},
    {L"PERFDUTYCYCLING", L"processor duty cycling", L"",
     L"Duty cycling PWM-throttles a core by rapidly gating it. That is extra jitter. Off (0) keeps the clock "
     L"a clock.",
     0, 1500, {0x4e4450b3, 0x6179, 0x4c19, {0x8e, 0x8b, 0x24, 0xad, 0x11, 0x6f, 0xd4, 0x35}}},
    {L"PERFINCTHRESHOLD", L"performance increase threshold", L"%",
     L"How busy a core must be before Windows raises the P-state. 85% (the guide value) stops the governor "
     L"from climbing on brief spikes, which pairs with a locked clock: fewer P-state DPCs.",
     85, 1500, {0x06cadf0e, 0x64ed, 0x448a, {0x89, 0x27, 0xce, 0x7b, 0xf9, 0x0e, 0xb3, 0x5d}}},
    {L"PERFINCTHRESHOLD1", L"performance increase threshold (class 1)", L"%",
     L"The same 95% climb threshold for efficiency-class cores, matching the guide's PERFINCTHRESHOLD1.",
     95, 1400, {0x06cadf0e, 0x64ed, 0x448a, {0x89, 0x27, 0xce, 0x7b, 0xf9, 0x0e, 0xb3, 0x5e}}},
    {L"PERFINCPOL", L"performance increase policy", L"",
     L"1 = Single. The kernel steps one P-state at a time instead of jumping (Rocket). With boost off this "
     L"is mostly documentation; written so the plan matches the guide exactly.",
     1, 1400, {0x465e1f50, 0xb1da, 0x4e66, {0xaa, 0x78, 0xd0, 0x1b, 0xa8, 0xd9, 0x93, 0xc5}}},
    {L"PERFDECPOL", L"performance decrease policy", L"",
     L"1 = Single. Symmetric with the increase policy so the governor does not slam the clock down in one jump.",
     1, 1400, {0x40fbefc0, 0x2e9d, 0x4d25, {0xa8, 0x5c, 0x18, 0x32, 0x6e, 0x80, 0x6d, 0x24}}},
};

const PpmTweak kStorageTweaks[] = {
    {L"ASPM", L"PCI Express link-state power management", L"",
     L"ASPM L0s/L1 adds a wake latency on every PCIe transaction. Off keeps the GPU and NVMe link fully awake "
     L"so a frame submit does not wait on a sleeping lane.",
     0, 1600, {0xee12f906, 0xd277, 0x404b, {0xb6, 0xda, 0xe5, 0xfa, 0x1a, 0x57, 0x6d, 0xf5}}, kSubPciExpress},
    {L"DISKIDLE", L"turn off hard disk after", L"s",
     L"0 = never. Spinning a disk down (or parking an SSD's internal idle) to save a few watts is a hitch "
     L"the next time you touch the pagefile or a shader cache.",
     0, 1500, {0x6738e2c4, 0xe8a5, 0x4a42, {0xb1, 0x6a, 0xe0, 0x40, 0xe7, 0x69, 0x75, 0x6e}}, kSubDisk},
    {L"USBSUSPEND", L"USB selective suspend", L"",
     L"Selective suspend powers down USB devices between polls. Mice, keyboards and DACs then take a frame "
     L"to wake, which shows up as polling spikes. Off keeps the controller live.",
     0, 1600, {0x48e6b7a6, 0x50f5, 0x4782, {0xa5, 0xd4, 0x53, 0xbb, 0x8f, 0x07, 0xe2, 0x26}}, kSubUsb},
};

// Low power only replaces a value when the setting itself changes how much the
// machine draws. Anything omitted here keeps the high-performance target.
struct LowSetting {
    const wchar_t* alias;
    DWORD value;
    const wchar_t* why;
};

const LowSetting kLowSettings[] = {
    {L"CPMINCORES", 0,
     L"Park idle cores. A parked core draws almost nothing, and Windows can unpark it when the work returns."},
    {L"CPMINCORES1", 0,
     L"The same parking floor for efficiency cores, so an idle E-core is not held awake."},
    {L"PERFCHECK", 15,
     L"15 ms lets the governor drop the clocks as soon as the work stops. A 5000 ms check would leave them high."},
    {L"IDLEDEMOTE", 20,
     L"Drop a performance state once the core is under 20% busy, instead of waiting until it is nearly idle."},
    {L"IDLEPROMOTE", 60,
     L"Climb back only after the core is actually busy, so a short spike does not boost."},
    {L"PERFAUTONOMOUS", 1,
     L"Autonomous mode lets the CPU hardware pick the efficient bin. That is the lower-power choice."},
    {L"PROCTHROTTLEMIN", 5,
     L"A 5% floor is the Power Saver value. The core can idle. 0% can stall the package, so it is not used."},
    {L"PROCTHROTTLEMAX", 99,
     L"99% keeps turbo off. That is the largest steady cut the processor plan can make."},
    {L"PROCTHROTTLEMIN1", 5, L"The same 5% floor for efficiency cores."},
    {L"PROCTHROTTLEMAX1", 99, L"The same 99% ceiling for efficiency cores, so those cores do not turbo either."},
    {L"PERFBOOSTPOL", 0, L"Do not ask for boost. Boost is extra power on top of the base clock."},
    {L"PERFBOOSTMODE", 0,
     L"Boost stays off. Disabled is the least power this setting has; efficient boost would still raise clocks."},
    {L"PERFEPP", 100, L"100 is the energy end of the CPPC preference. 0 is the performance end."},
    {L"PERFEPP1", 100, L"The same energy preference for efficiency cores."},
    {L"LATENCYHINTPERF", 0,
     L"A multimedia latency hint must not jump the core to full clocks. 0 keeps that hint from spending power."},
    {L"PERFDUTYCYCLING", 1, L"Duty cycling gates the clock between pieces of work instead of leaving it running."},
    {L"PERFINCTHRESHOLD", 99, L"The core has to be almost fully busy before the clock rises."},
    {L"PERFINCTHRESHOLD1", 99, L"The same reluctant rise for efficiency cores."},
    {L"PERFDECPOL", 2, L"Rocket drops the clock in one step when the load leaves, instead of stepping down slowly."},
    {L"ASPM", 2,
     L"Maximum power savings lets the PCIe link sleep. That is the opposite of holding every lane awake."},
    {L"DISKIDLE", 300,
     L"Spin the disk down after 5 idle minutes. Never (0) keeps a drive drawing power all day."},
    {L"USBSUSPEND", 1,
     L"Selective suspend powers USB devices down between polls. Off keeps every controller awake."},
};

const LowSetting* FindLow(const wchar_t* alias) {
    for (const auto& row : kLowSettings) {
        if (wcscmp(row.alias, alias) == 0) return &row;
    }
    return nullptr;
}

DWORD PpmTarget(const PpmTweak& t) {
    if (!gui::LowPower()) return t.target;
    const LowSetting* row = FindLow(t.alias);
    return row ? row->value : t.target;
}

const wchar_t* PpmWhy(const PpmTweak& t) {
    if (!gui::LowPower()) return t.why;
    const LowSetting* row = FindLow(t.alias);
    return row && row->why ? row->why : t.why;
}

std::wstring CpuBrand() {
    int lim[4] = {};
    __cpuid(lim, 0x80000000);
    if (static_cast<unsigned>(lim[0]) < 0x80000004) return L"CPU";
    int regs[12] = {};
    __cpuid(&regs[0], 0x80000002);
    __cpuid(&regs[4], 0x80000003);
    __cpuid(&regs[8], 0x80000004);
    char brand[49] = {};
    memcpy(brand, regs, 48);
    std::wstring out;
    bool skipSpace = true;
    for (char c : brand) {
        if (!c) break;
        if (c == ' ' && skipSpace) continue;
        skipSpace = false;
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out.empty() ? L"CPU" : out;
}

bool CpuIsHybrid() {
    using Fn = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
    const auto getInfo = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemCpuSetInformation"));
    if (!getInfo) return false;
    ULONG len = 0;
    getInfo(nullptr, 0, &len, GetCurrentProcess(), 0);
    if (!len) return false;
    std::vector<char> buf(len);
    if (!getInfo(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()), len, &len, GetCurrentProcess(), 0)) {
        return false;
    }
    DWORD offset = 0;
    while (offset < len) {
        auto* info = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buf.data() + offset);
        if (info->Size == 0) break;
        if (info->Type == CpuSetInformation && info->CpuSet.EfficiencyClass != 0) return true;
        offset += info->Size;
    }
    return false;
}

bool ReadPowerIndex(GUID* scheme, const GUID& sub, const GUID& setting, bool ac, DWORD& value) {
    const DWORD rc = ac ? PowerReadACValueIndex(nullptr, scheme, const_cast<GUID*>(&sub), const_cast<GUID*>(&setting), &value)
                        : PowerReadDCValueIndex(nullptr, scheme, const_cast<GUID*>(&sub), const_cast<GUID*>(&setting), &value);
    return rc == ERROR_SUCCESS;
}

bool WritePowerIndex(GUID* scheme, const GUID& sub, const GUID& setting, bool ac, DWORD value) {
    const DWORD rc = ac ? PowerWriteACValueIndex(nullptr, scheme, const_cast<GUID*>(&sub), const_cast<GUID*>(&setting), value)
                        : PowerWriteDCValueIndex(nullptr, scheme, const_cast<GUID*>(&sub), const_cast<GUID*>(&setting), value);
    return rc == ERROR_SUCCESS;
}

DWORD CurrentPerfCheckMs() {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) return 0;
    DWORD value = 0;
    bool ok = false;
    for (const auto& t : kPpmTweaks) {
        if (wcscmp(t.alias, L"PERFCHECK") == 0) {
            ok = ReadPowerIndex(scheme, t.subgroup, t.setting, true, value);
            break;
        }
    }
    LocalFree(scheme);
    return ok ? value : 0;
}

gui::CpuProbeView ProbeCpu() {
    gui::CpuProbeView p;
    p.cpuName = CpuBrand();
    p.hybrid = CpuIsHybrid();
    p.perfCheckMs = CurrentPerfCheckMs();
    DWORD applied = 0;
    p.alreadyApplied = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmApplied", applied) && applied != 0;

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    p.nLogical = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
    std::vector<ProcessorPowerInformation> info(p.nLogical);
    auto query = [&]() -> bool {
        return CallNtPowerInformation(ProcessorInformation, nullptr, 0, info.data(),
                                      static_cast<ULONG>(info.size() * sizeof(ProcessorPowerInformation))) == 0;
    };

    Sleep(120);
    if (!query()) {
        p.mode = gui::CpuProbeView::Mode::Unknown;
        p.reason = L"CallNtPowerInformation(ProcessorInformation) failed";
        return p;
    }
    unsigned idleMin = 0xFFFFFFFFu, idleMax = 0, cap = 0;
    for (const auto& c : info) {
        idleMin = std::min(idleMin, static_cast<unsigned>(c.CurrentMhz));
        idleMax = std::max(idleMax, static_cast<unsigned>(c.CurrentMhz));
        cap = std::max(cap, static_cast<unsigned>(c.MaxMhz));
    }
    p.idleMhz = idleMin;
    p.maxMhz = cap;

    const ULONGLONG busyUntil = GetTickCount64() + 90;
    volatile unsigned sink = 0;
    while (GetTickCount64() < busyUntil) sink += 1;
    (void)sink;
    if (!query()) {
        p.mode = gui::CpuProbeView::Mode::Unknown;
        p.reason = L"frequency query failed after the load probe";
        return p;
    }
    unsigned busyMax = 0;
    for (const auto& c : info) {
        busyMax = std::max(busyMax, static_cast<unsigned>(c.CurrentMhz));
        cap = std::max(cap, static_cast<unsigned>(c.MaxMhz));
    }
    p.busyMhz = busyMax;
    p.maxMhz = cap;

    const unsigned swing = (busyMax > idleMin) ? busyMax - idleMin : 0;
    const bool atCap = cap != 0 && idleMin + 50 >= cap && busyMax + 50 >= cap;
    if (swing > 80) {
        p.mode = gui::CpuProbeView::Mode::Dynamic;
        p.reason = Format(L"frequency scaled %u -> %u MHz under load (turbo/PBO/SpeedStep is active)", idleMin,
                          busyMax);
    } else if (atCap) {
        p.mode = gui::CpuProbeView::Mode::Locked;
        p.reason = Format(L"frequency held at %u MHz idle and busy (static / locked multiplier)", busyMax);
    } else if (cap && idleMax + 50 < cap && swing <= 80) {
        // Parked below max but didn't climb in 90 ms: still treat as dynamic so
        // we do not delay a slow boost.
        p.mode = gui::CpuProbeView::Mode::Dynamic;
        p.reason = Format(L"running at %u MHz with headroom to %u MHz; not treating as locked", idleMin, cap);
    } else {
        p.mode = gui::CpuProbeView::Mode::Unknown;
        p.reason = Format(L"idle %u MHz, busy %u MHz, max %u MHz — could not classify", idleMin, busyMax, cap);
    }
    if (p.hybrid) p.reason += L" (hybrid P+E CPU)";
    return p;
}

void PrintCpuProbe(const gui::CpuProbeView& p) {
    Out(Format(L"CPU: %s  (%u logical processors%s)", p.cpuName.c_str(), p.nLogical,
               p.hybrid ? L", hybrid" : L""));
    Out(Format(L"  frequency: idle %u MHz, busy %u MHz, cap %u MHz", p.idleMhz, p.busyMhz, p.maxMhz));
    if (p.perfCheckMs) Out(Format(L"  current processor performance time check interval: %u ms", p.perfCheckMs));
    const wchar_t* label = p.mode == gui::CpuProbeView::Mode::Locked ? L"LOCKED / static"
                          : p.mode == gui::CpuProbeView::Mode::Dynamic ? L"DYNAMIC (turbo/PBO)"
                                                                      : L"UNCLEAR";
    Out(Format(L"  classified: %s — %s", label, p.reason.c_str()));
}

void UnhidePowerSetting(const GUID& sub, const GUID& setting) {
    PowerWriteSettingAttributes(const_cast<GUID*>(&sub), const_cast<GUID*>(&setting), 0);
    const std::wstring key = Format(L"SYSTEM\\CurrentControlSet\\Control\\Power\\PowerSettings\\%s\\%s",
                                    GuidBare(sub).c_str(), GuidBare(setting).c_str());
    DWORD attr = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, key.c_str(), L"Attributes", attr)) {
        RegSetDword(HKEY_LOCAL_MACHINE, key.c_str(), L"Attributes", attr & ~1u);
    } else {
        RegSetDword(HKEY_LOCAL_MACHINE, key.c_str(), L"Attributes", 2);
    }
    PowerCfg(Format(L"/attributes %s %s -ATTRIB_HIDE", GuidBare(sub).c_str(), GuidBare(setting).c_str()));
}

bool PowerCfgWriteIndex(const GUID& sub, const GUID& setting, DWORD value, bool ac) {
    return PowerCfg(Format(L"/%s SCHEME_CURRENT %s %s %lu", ac ? L"setacvalueindex" : L"setdcvalueindex",
                           GuidBare(sub).c_str(), GuidBare(setting).c_str(), value)) == 0;
}

std::wstring FormatPpmChange(const PpmTweak& t, DWORD from, bool had) {
    const DWORD want = PpmTarget(t);
    if (!had) {
        if (t.unit[0] == L'\0') return Format(L"(hidden/unread)  \u2192  %lu", want);
        return Format(L"(hidden/unread)  \u2192  %lu%s", want, t.unit);
    }
    if (t.unit[0] == L'\0') return Format(L"%lu  \u2192  %lu", from, want);
    return Format(L"%lu%s  \u2192  %lu%s", from, t.unit, want, t.unit);
}

bool ActivateUltimatePerformance(std::wstring& detail) {
    const wchar_t* kUltimate = L"e9a42b02-d5df-448d-aa00-03a2192483d7";
    const wchar_t* kHigh = L"8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c";
    if (PowerCfg(Format(L"/setactive %s", kUltimate)) == 0) {
        detail = L"Ultimate Performance is now the active plan";
        return true;
    }
    PowerCfg(Format(L"/duplicatescheme %s", kUltimate));
    if (PowerCfg(Format(L"/setactive %s", kUltimate)) == 0) {
        detail = L"duplicated Ultimate Performance and set it active";
        return true;
    }
    if (PowerCfg(Format(L"/setactive %s", kHigh)) == 0) {
        detail = L"Ultimate Performance is not on this SKU; High Performance is active instead";
        return true;
    }
    detail = L"could not switch the Windows power plan";
    return false;
}

bool ActivatePowerSaver(std::wstring& detail) {
    const wchar_t* kSaver = L"a1841308-3541-4fab-bc81-f71556f20b4a";
    if (PowerCfg(Format(L"/setactive %s", kSaver)) == 0) {
        detail = L"Power Saver is now the active plan";
        return true;
    }
    PowerCfg(Format(L"/duplicatescheme %s", kSaver));
    if (PowerCfg(Format(L"/setactive %s", kSaver)) == 0) {
        detail = L"duplicated Power Saver and set it active";
        return true;
    }
    detail = L"could not switch to the Power Saver plan";
    return false;
}

bool ActivateModePlan(std::wstring& detail) {
    return gui::LowPower() ? ActivatePowerSaver(detail) : ActivateUltimatePerformance(detail);
}

bool ApplyPpmTweaks() {
    // Asking for the CPU step is asking for the tuned plan, so Balanced gives way first.
    if (gui::ActiveProfile() == gui::Profile::Balanced) {
        std::wstring detail;
        gui::SetChosenProfile(gui::Profile::Performance);
        ApplyProfileImpl(gui::Profile::Performance, detail);
        Out(L"The Balanced profile was active. Switched to Performance for this step.");
    }
    // What was there before is kept from the first run only. A later run finds its own
    // values in place, and saving those would leave nothing to go back to.
    DWORD appliedBefore = 0;
    const bool keepSaved = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmApplied", appliedBefore) && appliedBefore != 0;
    GUID* previous = nullptr;
    if (PowerGetActiveScheme(nullptr, &previous) == ERROR_SUCCESS && previous) {
        wchar_t guidText[64] = {};
        if (!keepSaved && StringFromGUID2(*previous, guidText, _countof(guidText)) > 0) {
            RegSetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmPreviousScheme", guidText);
        }
        LocalFree(previous);
    }

    if (gui::LowPower()) {
        Narrate(L"CPU Tune",
                L"Switch to Power Saver, then write the processor settings that draw the least: idle cores may "
                L"park, the floor is 5%, the ceiling is 99% so turbo stays off, and the energy preference is 100. "
                L"Threaded DPCs stay disabled.");
        ReportPhase(L"CPU TUNE", L"Power Saver, low-power PPM, ThreadDpcEnable");
        Out(L"Applying CPU Tune: Power Saver, then the low-power PPM settings, then ThreadDpcEnable=0.");
    } else {
        Narrate(L"CPU Tune",
                L"Switch to Ultimate Performance, then write every Processor Power Management value from the "
                L"tuning guide: parking off, min/max 100%, PERFCHECK 5000 ms, boost mode off, increase "
                L"threshold 85/95, increase/decrease policy Single, autonomous off. Threaded DPCs are "
                L"disabled in the kernel so those periodic checks stop stealing slices from the game thread.");
        ReportPhase(L"CPU TUNE", L"Ultimate Performance, PPM, ThreadDpcEnable");
        Out(L"Applying CPU Tune: Ultimate Performance power plan, then every PPM setting, then ThreadDpcEnable=0.");
    }

    std::vector<gui::PpmStepView> steps;
    steps.reserve(_countof(kPpmTweaks) + 2);
    {
        gui::PpmStepView s;
        if (gui::LowPower()) {
            s.alias = L"POWERSAVER";
            s.title = L"Power Saver power plan";
            s.why = L"Power Saver is the base the low-power values are written onto. Ultimate Performance would "
                    L"keep waking cores underneath them.";
            s.change = L"SCHEME_CURRENT  \u2192  Power Saver";
        } else {
            s.alias = L"ULTIMATE";
            s.title = L"Ultimate Performance power plan";
            s.why = L"The Ultimate Performance plan (or High Performance if this SKU lacks it) is the base the "
                    L"guide writes PPM values onto. Balanced will keep re-parking cores underneath our settings.";
            s.change = L"SCHEME_CURRENT  \u2192  Ultimate Performance";
        }
        steps.push_back(std::move(s));
    }
    for (const auto& t : kPpmTweaks) {
        gui::PpmStepView s;
        s.alias = t.alias;
        s.title = t.title;
        s.why = PpmWhy(t);
        s.status = 0;
        steps.push_back(std::move(s));
    }
    {
        gui::PpmStepView s;
        s.alias = L"THREADDPC";
        s.title = L"threaded DPCs";
        s.why = L"ThreadDpcEnable lets the kernel run DPCs on extra threads, which is more throughput and "
                L"more jitter. 0 forces DPCs onto the interrupting CPU so a frame is not preempted by a "
                L"park/P-state DPC on another core. Takes effect after the next reboot.";
        s.change = L"ThreadDpcEnable  \u2192  0";
        steps.push_back(std::move(s));
    }
    PublishPpm(steps);
    Dwell(1200);

    steps[0].status = 1;
    PublishPpm(steps);
    Narrate(steps[0].title, steps[0].why);
    Dwell(1600);
    std::wstring planDetail;
    const bool planOk = ActivateModePlan(planDetail);
    steps[0].change = planDetail;
    steps[0].status = planOk ? 2 : 3;
    PublishPpm(steps);
    Out(Format(L"  power plan: %s", planDetail.c_str()));
    Dwell(600);

    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) {
        Err(L"PowerGetActiveScheme failed; cannot apply PPM tweaks.");
        return false;
    }
    wchar_t guidText[64] = {};
    if (StringFromGUID2(*scheme, guidText, _countof(guidText)) > 0) {
        RegSetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmScheme", guidText);
    }

    int wrote = 0, failed = 0;
    for (size_t i = 0; i < _countof(kPpmTweaks); ++i) {
        if (FeedCancelled()) {
            LocalFree(scheme);
            return false;
        }
        const auto& t = kPpmTweaks[i];
        const size_t si = i + 1;
        UnhidePowerSetting(t.subgroup, t.setting);
        DWORD ac = 0, dc = 0;
        const bool hadAc = ReadPowerIndex(scheme, t.subgroup, t.setting, true, ac);
        const bool hadDc = ReadPowerIndex(scheme, t.subgroup, t.setting, false, dc);
        const DWORD from = hadAc ? ac : dc;
        steps[si].status = 1;
        steps[si].change = FormatPpmChange(t, from, hadAc || hadDc);
        PublishPpm(steps);
        Narrate(t.title, PpmWhy(t));
        ReportPhase(L"CPU TUNE", Format(L"%s  %s", t.alias, steps[si].change.c_str()));

        Out(L"");
        Out(Format(L"  %s (%s)", t.title, t.alias));
        Out(Format(L"    %s", PpmWhy(t)));
        Out(Format(L"    %s", steps[si].change.c_str()));

        Dwell(t.dwellMs);
        if (FeedCancelled()) {
            LocalFree(scheme);
            return false;
        }

        if (hadAc && !keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_ac", t.alias).c_str(), ac);
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_hadAc", t.alias).c_str(), 1);
        }
        if (hadDc && !keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_dc", t.alias).c_str(), dc);
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_hadDc", t.alias).c_str(), 1);
        }

        const DWORD want = PpmTarget(t);
        bool acOk = WritePowerIndex(scheme, t.subgroup, t.setting, true, want) ||
                    PowerCfgWriteIndex(t.subgroup, t.setting, want, true);
        bool dcOk = WritePowerIndex(scheme, t.subgroup, t.setting, false, want) ||
                    PowerCfgWriteIndex(t.subgroup, t.setting, want, false);
        DWORD confirm = 0;
        const bool confirmed = ReadPowerIndex(scheme, t.subgroup, t.setting, true, confirm) && confirm == want;
        if (!acOk && !dcOk && !confirmed) {
            Err(Format(L"  write failed for %s (API and powercfg). Continuing with the rest.", t.alias));
            steps[si].status = 3;
            steps[si].change = Format(L"%s  (write failed)", steps[si].change.c_str());
            PublishPpm(steps);
            ++failed;
            Dwell(600);
            continue;
        }
        Out(Format(L"    written%s.", confirmed ? Format(L" (confirmed %lu)", confirm).c_str() : L""));
        steps[si].status = 2;
        if (confirmed) steps[si].change = FormatPpmChange(t, from, hadAc || hadDc);
        PublishPpm(steps);
        ++wrote;
        Dwell(500);
    }

    PowerSetActiveScheme(nullptr, scheme);
    PowerCfg(L"/setactive SCHEME_CURRENT");
    LocalFree(scheme);

    {
        const size_t ti = steps.size() - 1;
        steps[ti].status = 1;
        PublishPpm(steps);
        Narrate(steps[ti].title, steps[ti].why);
        ReportPhase(L"CPU TUNE", L"ThreadDpcEnable  \u2192  0");
        Dwell(1800);
        DWORD prev = 0;
        const bool had = RegGetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kThreadDpcName, prev);
        if (!keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ThreadDpcHad", had ? 1 : 0);
            if (had) RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ThreadDpcPrev", prev);
        }
        const bool ok = RegSetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kThreadDpcName, 0);
        steps[ti].status = ok ? 2 : 3;
        steps[ti].change = had ? Format(L"%lu  \u2192  0", prev) : L"(unset)  \u2192  0";
        PublishPpm(steps);
        if (ok) {
            ++wrote;
            Out(L"    ThreadDpcEnable written. Reboot for the kernel to pick it up.");
        } else {
            ++failed;
            Err(L"    ThreadDpcEnable write failed.");
        }
        Dwell(600);
    }

    if (!wrote && !planOk) {
        Err(L"No CPU Tune setting could be written.");
        return false;
    }
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmApplied", 1);
    if (gui::LowPower()) {
        Narrate(L"PPM applied",
                Format(L"Wrote %d processor power setting(s)%s. Idle cores can park and turbo stays off. "
                       L"Uninstall restores the previous values.",
                       wrote, failed ? Format(L", %d could not be confirmed", failed).c_str() : L""));
        Out(Format(L"Applied %d PPM tweak(s)%s.", wrote,
                   failed ? Format(L", %d failed confirmation", failed).c_str() : L""));
        Out(L"Lower idle power is the point of this mode; uninstall restores the previous values.");
    } else {
        Narrate(L"PPM applied",
                Format(L"Wrote %d processor power setting(s)%s. Periodic P-state and parking DPCs now fire at "
                       L"most every 5 seconds. Idle power and heat will rise; uninstall restores the previous values.",
                       wrote, failed ? Format(L", %d could not be confirmed", failed).c_str() : L""));
        Out(Format(L"Applied %d PPM tweak(s)%s.", wrote,
                   failed ? Format(L", %d failed confirmation", failed).c_str() : L""));
        Out(L"Higher idle power/heat is expected; uninstall restores the previous values.");
    }
    Dwell(1400);
    return true;
}

bool RestorePpmTweaks() {
    DWORD applied = 0;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmApplied", applied) || !applied) return true;

    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) {
        Err(L"PowerGetActiveScheme failed; PPM values were not restored.");
        return false;
    }
    int restored = 0;
    for (const auto& t : kPpmTweaks) {
        DWORD flag = 0, value = 0;
        if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_hadAc", t.alias).c_str(), flag) && flag &&
            RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_ac", t.alias).c_str(), value)) {
            if (WritePowerIndex(scheme, t.subgroup, t.setting, true, value)) ++restored;
        }
        flag = 0;
        value = 0;
        if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_hadDc", t.alias).c_str(), flag) && flag &&
            RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Ppm_%s_dc", t.alias).c_str(), value)) {
            WritePowerIndex(scheme, t.subgroup, t.setting, false, value);
        }
    }
    PowerSetActiveScheme(nullptr, scheme);
    LocalFree(scheme);

    DWORD hadDpc = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ThreadDpcHad", hadDpc)) {
        if (hadDpc) {
            DWORD prev = 0;
            if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ThreadDpcPrev", prev)) {
                RegSetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kThreadDpcName, prev);
                ++restored;
            }
        } else {
            RegDeleteValueName(HKEY_LOCAL_MACHINE, kKernelRegKey, kThreadDpcName);
            ++restored;
        }
    }

    std::wstring prevScheme;
    if (RegGetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmPreviousScheme", prevScheme) && prevScheme.size() > 2) {
        PowerCfg(L"/setactive " + prevScheme);
    }

    Out(Format(L"Restored %d PPM setting(s) to their previous values.", restored));
    return restored > 0 || kPpmTweaks[0].alias != nullptr;
}

bool DisableServiceTracked(const wchar_t* name);

bool ApplyPowerTable(const PpmTweak* table, size_t count, std::vector<gui::PpmStepView>& steps, size_t start,
                     const wchar_t* phase, int& wrote, int& failed, bool keepSaved) {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) return false;
    for (size_t i = 0; i < count; ++i) {
        if (FeedCancelled()) {
            LocalFree(scheme);
            return false;
        }
        const auto& t = table[i];
        const size_t si = start + i;
        UnhidePowerSetting(t.subgroup, t.setting);
        DWORD ac = 0, dc = 0;
        const bool hadAc = ReadPowerIndex(scheme, t.subgroup, t.setting, true, ac);
        const bool hadDc = ReadPowerIndex(scheme, t.subgroup, t.setting, false, dc);
        const DWORD from = hadAc ? ac : dc;
        steps[si].status = 1;
        steps[si].change = FormatPpmChange(t, from, hadAc || hadDc);
        steps[si].why = PpmWhy(t);
        PublishPpm(steps);
        Narrate(t.title, PpmWhy(t));
        ReportPhase(phase, Format(L"%s  %s", t.alias, steps[si].change.c_str()));
        Out(L"");
        Out(Format(L"  %s (%s)", t.title, t.alias));
        Out(Format(L"    %s", PpmWhy(t)));
        Out(Format(L"    %s", steps[si].change.c_str()));
        Dwell(t.dwellMs);
        if (hadAc && !keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_ac", t.alias).c_str(), ac);
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_hadAc", t.alias).c_str(), 1);
        }
        if (hadDc && !keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_dc", t.alias).c_str(), dc);
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_hadDc", t.alias).c_str(), 1);
        }
        const DWORD want = PpmTarget(t);
        bool acOk = WritePowerIndex(scheme, t.subgroup, t.setting, true, want) ||
                    PowerCfgWriteIndex(t.subgroup, t.setting, want, true);
        bool dcOk = WritePowerIndex(scheme, t.subgroup, t.setting, false, want) ||
                    PowerCfgWriteIndex(t.subgroup, t.setting, want, false);
        DWORD confirm = 0;
        const bool confirmed = ReadPowerIndex(scheme, t.subgroup, t.setting, true, confirm) && confirm == want;
        if (!acOk && !dcOk && !confirmed) {
            steps[si].status = 3;
            ++failed;
        } else {
            steps[si].status = 2;
            ++wrote;
            Out(L"    written.");
        }
        PublishPpm(steps);
        Dwell(400);
    }
    PowerSetActiveScheme(nullptr, scheme);
    LocalFree(scheme);
    return true;
}

bool RestorePowerTable(const PpmTweak* table, size_t count) {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) return false;
    int restored = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& t = table[i];
        DWORD flag = 0, value = 0;
        if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_hadAc", t.alias).c_str(), flag) && flag &&
            RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_ac", t.alias).c_str(), value)) {
            if (WritePowerIndex(scheme, t.subgroup, t.setting, true, value)) ++restored;
        }
        flag = 0;
        value = 0;
        if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_hadDc", t.alias).c_str(), flag) && flag &&
            RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Pwr_%s_dc", t.alias).c_str(), value)) {
            WritePowerIndex(scheme, t.subgroup, t.setting, false, value);
        }
    }
    PowerSetActiveScheme(nullptr, scheme);
    LocalFree(scheme);
    return restored > 0;
}

bool CreateRestorePoint(std::wstring& detail) {
    HMODULE sr = LoadLibraryW(L"srclient.dll");
    if (!sr) {
        detail = L"srclient.dll not available (System Restore is not installed)";
        return false;
    }
    struct RestorePointInfo {
        DWORD dwEventType;
        DWORD dwRestorePtType;
        INT64 llSequenceNumber;
        WCHAR szDescription[256];
    };
    struct StateMgrStatus {
        DWORD nStatus;
        INT64 llSequenceNumber;
    };
    using Fn = BOOL(WINAPI*)(RestorePointInfo*, StateMgrStatus*);
    auto setPt = reinterpret_cast<Fn>(GetProcAddress(sr, "SRSetRestorePointW"));
    if (!setPt) {
        FreeLibrary(sr);
        detail = L"SRSetRestorePointW missing";
        return false;
    }
    RestorePointInfo begin{};
    begin.dwEventType = 100;       // BEGIN_SYSTEM_CHANGE
    begin.dwRestorePtType = 12;    // MODIFY_SETTINGS
    wcscpy_s(begin.szDescription, L"Synchronus pre-tune");
    StateMgrStatus st{};
    const BOOL ok = setPt(&begin, &st);
    if (ok) {
        RestorePointInfo end = begin;
        end.dwEventType = 101;  // END_SYSTEM_CHANGE
        end.llSequenceNumber = st.llSequenceNumber;
        setPt(&end, &st);
        detail = Format(L"restore point #%lld created", static_cast<long long>(st.llSequenceNumber));
    } else {
        detail = Format(L"System Restore refused the checkpoint (status %lu). Enable it in System Protection.",
                        st.nStatus);
    }
    FreeLibrary(sr);
    return ok != 0;
}

bool ApplyPrepareTweaks() {
    Narrate(L"Prepare",
            L"Creates a System Restore point named 'Synchronus pre-tune' so you can roll back if a later "
            L"change is unstable.");
    ReportPhase(L"PREPARE", L"creating a System Restore point");
    std::vector<gui::PpmStepView> steps(2);
    steps[0].alias = L"SYSPROTECT";
    steps[0].title = L"enable System Restore on C:";
    steps[0].why = L"Windows only creates restore points if System Protection is on for the system drive.";
    steps[0].change = L"Enable-ComputerRestore -Drive C:\\";
    steps[1].alias = L"RESTOREPT";
    steps[1].title = L"create restore point";
    steps[1].why = L"Named 'Synchronus pre-tune' so you can roll back from System Restore if anything is unstable.";
    steps[1].change = L"SRSetRestorePoint  \u2192  Synchronus pre-tune";
    PublishPpm(steps);
    Dwell(1000);

    steps[0].status = 1;
    PublishPpm(steps);
    Narrate(steps[0].title, steps[0].why);
    Dwell(1400);
    const DWORD en = RunPowerShell(L"Enable-ComputerRestore -Drive 'C:\\' -ErrorAction SilentlyContinue", 60000);
    steps[0].status = 2;
    steps[0].change = en == 0 ? L"System Protection enabled (or already on)" : L"Enable-ComputerRestore returned a warning; continuing";
    PublishPpm(steps);
    Out(Format(L"  System Protection: %s", steps[0].change.c_str()));

    steps[1].status = 1;
    PublishPpm(steps);
    Narrate(steps[1].title, steps[1].why);
    ReportPhase(L"PREPARE", L"writing the restore point (this can take a minute)");
    Dwell(800);
    std::wstring detail;
    const bool ok = CreateRestorePoint(detail);
    steps[1].change = detail;
    steps[1].status = ok ? 2 : 3;
    PublishPpm(steps);
    Out(Format(L"  restore point: %s", detail.c_str()));
    Dwell(800);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PrepareApplied", 1);
    if (ok) RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"RestorePointOk", 1);
    // A missing restore point is a warning, not a hard failure — the rest of the
    // workflow can still run; Review will call it out.
    return true;
}

bool ApplyMemoryTweaks() {
    Narrate(L"Memory",
            gui::LowPower()
                ? L"XMP/DOCP and timings live in BIOS, listed on the restart screen. In Windows we make sure a "
                  L"pagefile exists, and we leave memory compression on so standby pages are not written out to disk."
                : L"XMP/DOCP and timings live in BIOS, listed on the restart screen. In Windows we make sure a "
                  L"pagefile exists so the kernel is not forced into a zero-pagefile panic under load, and we "
                  L"turn off memory compression which trades CPU for RAM and adds jitter.");
    ReportPhase(L"MEMORY", L"pagefile and memory compression");
    std::vector<gui::PpmStepView> steps(2);
    steps[0].alias = L"PAGEFILE";
    steps[0].title = L"system-managed pagefile";
    steps[0].why = L"A missing pagefile makes Windows refuse large allocations and hitch on commit. "
                   L"System-managed (min/max chosen by Windows) is the guide default. If you already set "
                   L"a manual size it is left alone.";
    steps[0].change = L"AutomaticManagedPagefile  \u2192  True";
    steps[1].alias = L"MEMCOMP";
    steps[1].title = L"memory compression";
    if (gui::LowPower()) {
        steps[1].why = L"Compression stays on. Squeezing standby pages costs a short burst of CPU and avoids "
                       L"paging to disk, which draws more over a long idle.";
        steps[1].change = L"Enable-MMAgent -MemoryCompression";
    } else {
        steps[1].why = L"The MemCompression store compresses standby pages on a CPU thread. That is extra "
                       L"DPC work on a latency-sensitive box. Disabled here; uninstall turns it back on.";
        steps[1].change = L"Disable-MMAgent -MemoryCompression";
    }
    PublishPpm(steps);
    Dwell(1000);

    steps[0].status = 1;
    PublishPpm(steps);
    Narrate(steps[0].title, steps[0].why);
    Dwell(1400);
    const DWORD pf = RunHiddenWait(System32(L"wbem\\wmic.exe"),
                                   L"computersystem where name=\"%computername%\" get AutomaticManagedPagefile /value",
                                   15000);
    (void)pf;
    const DWORD setPf = RunHiddenWait(System32(L"wbem\\wmic.exe"),
                                      L"computersystem where name=\"%computername%\" set AutomaticManagedPagefile=True",
                                      20000);
    steps[0].status = setPf == 0 ? 2 : 3;
    steps[0].change = setPf == 0 ? L"AutomaticManagedPagefile = True" : L"wmic could not set the pagefile (already managed, or WMIC removed)";
    PublishPpm(steps);
    Out(Format(L"  pagefile: %s", steps[0].change.c_str()));
    Dwell(500);

    steps[1].status = 1;
    PublishPpm(steps);
    Narrate(steps[1].title, steps[1].why);
    Dwell(1600);
    const bool lowPower = gui::LowPower();
    const DWORD mc = RunPowerShell(lowPower ? L"Enable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0"
                                             : L"$a = Get-MMAgent -ErrorAction SilentlyContinue; "
                                               L"if ($a) { $script:was = [int]$a.MemoryCompression; "
                                               L"Disable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue }; "
                                               L"exit 0",
                                   40000);
    DWORD had = 0;
    // Remember a disable so uninstall can Enable-MMAgent. Low power leaves compression on.
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemCompDisabled", lowPower ? 0 : 1);
    const bool ok = mc == 0;
    steps[1].status = ok ? 2 : 3;
    steps[1].change = ok ? (lowPower ? L"MemoryCompression  \u2192  on" : L"MemoryCompression  \u2192  off")
                         : (lowPower ? L"Enable-MMAgent failed (MMAgent cmdlet missing?)"
                                     : L"Disable-MMAgent failed (MMAgent cmdlet missing?)");
    PublishPpm(steps);
    Out(Format(L"  memory compression: %s", steps[1].change.c_str()));
    Dwell(600);
    (void)had;
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemoryApplied", 1);
    return steps[0].status == 2 || steps[1].status == 2;
}

bool RestoreMemoryTweaks() {
    DWORD applied = 0;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemoryApplied", applied) || !applied) return true;
    DWORD disabled = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemCompDisabled", disabled) && disabled) {
        RunPowerShell(L"Enable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue", 30000);
        Out(L"Re-enabled memory compression.");
    }
    return true;
}

bool SetDiskWriteCache(int& enabled, int& failed) {
    enabled = 0;
    failed = 0;
    for (int i = 0; i < 16; ++i) {
        const std::wstring path = Format(L"\\\\.\\PhysicalDrive%d", i);
        HANDLE disk = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (disk == INVALID_HANDLE_VALUE) continue;
        DISK_CACHE_INFORMATION info{};
        DWORD ret = 0;
        if (!DeviceIoControl(disk, IOCTL_DISK_GET_CACHE_INFORMATION, nullptr, 0, &info, sizeof(info), &ret, nullptr)) {
            CloseHandle(disk);
            ++failed;
            continue;
        }
        if (info.WriteCacheEnabled) {
            ++enabled;
            CloseHandle(disk);
            continue;
        }
        info.WriteCacheEnabled = TRUE;
        if (DeviceIoControl(disk, IOCTL_DISK_SET_CACHE_INFORMATION, &info, sizeof(info), nullptr, 0, &ret, nullptr)) {
            ++enabled;
        } else {
            ++failed;
        }
        CloseHandle(disk);
    }
    return enabled > 0;
}

bool ApplyStorageTweaks() {
    if (gui::LowPower()) {
        Narrate(L"Storage",
                L"PCIe link power saving at maximum, disks spun down after 5 idle minutes, USB selective suspend "
                L"on, TRIM on, SysMain disabled, hibernate on, write cache on, last-access timestamps off. "
                L"Indexing is left running so Start-menu search still works.");
    } else {
        Narrate(L"Storage",
                L"PCIe ASPM off, disks never spun down, USB selective suspend off, TRIM on, SysMain/Superfetch "
                L"disabled, hibernate off, write cache on, last-access timestamps off. Indexing (Windows Search) "
                L"is left running \u2014 killing WSearch breaks Start-menu search; disable it per-drive in "
                L"Indexing Options if you want that extra.");
    }
    ReportPhase(L"STORAGE", L"SSD, PCIe, USB, TRIM, SysMain");

    std::vector<gui::PpmStepView> steps;
    steps.reserve(_countof(kStorageTweaks) + 5);
    auto add = [&](const wchar_t* alias, const wchar_t* title, const wchar_t* why, const wchar_t* change) {
        gui::PpmStepView s;
        s.alias = alias;
        s.title = title;
        s.why = why;
        s.change = change;
        steps.push_back(std::move(s));
    };
    for (const auto& t : kStorageTweaks) add(t.alias, t.title, PpmWhy(t), L"");
    add(L"TRIM", L"TRIM / DisableDeleteNotify",
        L"TRIM lets the SSD erase unused blocks in the background so random writes stay fast. "
        L"DisableDeleteNotify=0 is TRIM on.",
        L"fsutil behavior set DisableDeleteNotify 0");
    add(L"SYSMAIN", L"SysMain (Superfetch)",
        L"SysMain prefetches from disk using a background thread. On a fast NVMe that is extra I/O "
        L"and CPU for little gain. Disabled; uninstall restores the previous start type.",
        L"SysMain  \u2192  disabled");
    if (gui::LowPower()) {
        add(L"HIBER", L"hibernate",
            L"Hibernate lets a long idle reach a near-off state instead of sitting in sleep and drawing power. "
            L"powercfg -h on keeps that path available.",
            L"powercfg -h on");
    } else {
        add(L"HIBER", L"hibernate",
            L"powercfg -h off deletes hiberfil.sys and stops the kernel from writing a RAM dump on sleep. "
            L"Fast Startup (which uses hibernate) is a common source of stale GPU state.",
            L"powercfg -h off");
    }
    add(L"WRITECACHE", L"disk write caching",
        L"Device Manager \u2192 Disk \u2192 Policies \u2192 Turn on write caching. The Pictus guide also "
        L"turns off buffer flushing (power-loss risk). We enable the cache; leave flush-off to you if you have a UPS.",
        L"WriteCacheEnabled  \u2192  1");
    add(L"LASTACCESS", L"NTFS last-access timestamps",
        L"Updating last-access on every read is extra metadata I/O. Disabled.",
        L"fsutil behavior set disablelastaccess 1");
    PublishPpm(steps);
    Dwell(1200);

    int wrote = 0, failed = 0;
    DWORD storageBefore = 0;
    const bool keepSaved = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"StorageApplied", storageBefore) && storageBefore != 0;
    if (gui::ActiveProfile() == gui::Profile::Balanced) {
        // These three live in the power plan, and Balanced has handed the plan back to Windows.
        for (size_t k = 0; k < _countof(kStorageTweaks); ++k) {
            steps[k].status = 2;
            steps[k].change = L"left to the Balanced profile";
        }
        PublishPpm(steps);
        Out(L"  The Balanced profile is active, so the power-plan storage settings are left to Windows.");
    } else if (!ApplyPowerTable(kStorageTweaks, _countof(kStorageTweaks), steps, 0, L"STORAGE", wrote, failed, keepSaved)) {
        Err(L"Could not open the active power scheme for storage tweaks.");
    }

    auto finish = [&](size_t i, bool ok, const std::wstring& change) {
        steps[i].status = ok ? 2 : 3;
        if (!change.empty()) steps[i].change = change;
        PublishPpm(steps);
        if (ok) ++wrote;
        else ++failed;
        Dwell(400);
    };

    size_t i = _countof(kStorageTweaks);
    steps[i].status = 1;
    PublishPpm(steps);
    Narrate(steps[i].title, steps[i].why);
    Dwell(1400);
    const DWORD trim = RunHidden(System32(L"fsutil.exe"), L"behavior set DisableDeleteNotify 0");
    finish(i, trim == 0, trim == 0 ? L"DisableDeleteNotify  \u2192  0 (TRIM on)" : L"fsutil TRIM set failed");

    ++i;
    steps[i].status = 1;
    PublishPpm(steps);
    Narrate(steps[i].title, steps[i].why);
    Dwell(1600);
    const bool sys = DisableServiceTracked(L"SysMain");
    finish(i, sys || true, sys ? L"SysMain stopped and disabled" : L"SysMain already absent or could not be changed");
    // Not-present counts as success.
    if (!sys) steps[i].status = 2;

    ++i;
    steps[i].status = 1;
    PublishPpm(steps);
    Narrate(steps[i].title, steps[i].why);
    Dwell(1400);
    const bool hiberOn = gui::LowPower();
    const DWORD hiber = PowerCfg(hiberOn ? L"-h on" : L"-h off");
    finish(i, hiber == 0,
           hiber == 0 ? (hiberOn ? L"hibernate on" : L"hibernate off, hiberfil.sys removed")
                      : (hiberOn ? L"powercfg -h on failed" : L"powercfg -h off failed"));

    ++i;
    steps[i].status = 1;
    PublishPpm(steps);
    Narrate(steps[i].title, steps[i].why);
    Dwell(1600);
    int on = 0, miss = 0;
    SetDiskWriteCache(on, miss);
    finish(i, on > 0, Format(L"write cache on for %d disk(s)%s", on,
                             miss ? Format(L", %d could not be changed", miss).c_str() : L""));

    ++i;
    steps[i].status = 1;
    PublishPpm(steps);
    Narrate(steps[i].title, steps[i].why);
    Dwell(1200);
    const DWORD last = RunHidden(System32(L"fsutil.exe"), L"behavior set disablelastaccess 1");
    finish(i, last == 0, last == 0 ? L"disablelastaccess  \u2192  1" : L"fsutil last-access set failed");

    PowerCfg(L"/setactive SCHEME_CURRENT");
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"StorageApplied", 1);
    Narrate(L"Storage tweaks applied",
            Format(L"Wrote %d storage setting(s)%s. CrystalDiskMark after a reboot is the check.",
                   wrote, failed ? Format(L", %d did not confirm", failed).c_str() : L""));
    Out(Format(L"Applied %d storage tweak(s)%s.", wrote,
               failed ? Format(L", %d failed", failed).c_str() : L""));
    Dwell(1000);
    return wrote > 0;
}

bool RestoreStorageTweaks() {
    DWORD applied = 0;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"StorageApplied", applied) || !applied) return true;
    RestorePowerTable(kStorageTweaks, _countof(kStorageTweaks));
    DWORD start = SERVICE_AUTO_START;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GpuSvc_SysMain_start", start) &&
        start != SERVICE_NO_CHANGE && start != SERVICE_DISABLED) {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        SC_HANDLE svc = scm ? OpenServiceW(scm, L"SysMain", SERVICE_CHANGE_CONFIG | SERVICE_START) : nullptr;
        if (svc) {
            ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, start, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr,
                                 nullptr, nullptr, nullptr, nullptr);
            StartServiceW(svc, 0, nullptr);
            CloseServiceHandle(svc);
        }
        if (scm) CloseServiceHandle(scm);
        Out(L"Restored SysMain start type.");
    }
    Out(L"Restored storage power settings. Hibernate and TRIM were not reverted.");
    return true;
}

// ---- network and audio steps ----------------------------------------------

gui::StepIo MakeStepIo() {
    gui::StepIo io;
    io.feed = g_feed;
    io.dwell = g_ppmDwell;
    io.out = [](const std::wstring& line) { Out(line); };
    io.err = [](const std::wstring& line) { Err(line); };
    return io;
}

bool ApplyNetworkTweaks() {
    gui::NetOptions options = gui::LoadNetOptions();
    // The Wi-Fi level lives in the power plan, and Balanced has handed the plan back to Windows.
    options.skipPlan = gui::ActiveProfile() == gui::Profile::Balanced;
    return gui::ApplyNetwork(MakeStepIo(), options);
}

bool ApplyAudioTweaks() { return gui::ApplyAudio(MakeStepIo()); }

// ---- profiles -------------------------------------------------------------
//
// Performance is the tuned power plan with the timer held. Balanced puts the
// power plan back the way it was before the tune and lets the timer go. The
// service keeps running in both and is told when the profile changes.

bool PlanExists(const GUID& plan) {
    for (ULONG index = 0; index < 64; ++index) {
        ULONG size = sizeof(GUID);
        GUID scheme{};
        if (PowerEnumerate(nullptr, nullptr, nullptr, ACCESS_SCHEME, index, reinterpret_cast<UCHAR*>(&scheme), &size) !=
            ERROR_SUCCESS)
            break;
        if (IsEqualGUID(scheme, plan)) return true;
    }
    return false;
}

std::wstring PlanName(const GUID& plan) {
    UCHAR buf[512] = {};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    if (PowerReadFriendlyName(nullptr, &plan, nullptr, nullptr, buf, &size) != ERROR_SUCCESS) return L"previous";
    return reinterpret_cast<const wchar_t*>(buf);
}

// 1 the service took the control, 0 there is no running service, -1 an older service that does not know it.
int TellServiceProfile() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 0;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_USER_DEFINED_CONTROL | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return 0;
    }
    SERVICE_STATUS status{};
    const BOOL ok = ControlService(svc, kServiceControlProfile, &status);
    const DWORD rc = ok ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (ok) return 1;
    return rc == ERROR_SERVICE_NOT_ACTIVE ? 0 : -1;
}

void WriteTableTargets(GUID* scheme, const PpmTweak* table, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const DWORD want = PpmTarget(table[i]);
        WritePowerIndex(scheme, table[i].subgroup, table[i].setting, true, want);
        WritePowerIndex(scheme, table[i].subgroup, table[i].setting, false, want);
    }
}

// Undoes tuned values found in `scheme`. inPlace means the tuned plan is the plan the PC
// had all along, so the values saved at the first tune go back. Otherwise only a plan that
// the repeated-drift fix wrote into is touched, and it returns to that plan's own defaults.
int RelaxTable(GUID* scheme, const PpmTweak* table, size_t count, const wchar_t* saved, bool inPlace, bool hardened) {
    int changed = 0;
    for (size_t i = 0; i < count; ++i) {
        const PpmTweak& t = table[i];
        for (int pass = 0; pass < 2; ++pass) {
            const bool ac = pass == 0;
            DWORD current = 0;
            if (!ReadPowerIndex(scheme, t.subgroup, t.setting, ac, current) || current != PpmTarget(t)) continue;
            DWORD back = 0;
            bool have = false;
            if (inPlace) {
                DWORD flag = 0;
                have = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey,
                                   Format(L"%s_%s_had%s", saved, t.alias, ac ? L"Ac" : L"Dc").c_str(), flag) &&
                       flag &&
                       RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"%s_%s_%s", saved, t.alias, ac ? L"ac" : L"dc").c_str(),
                                   back);
            } else if (hardened) {
                have = (ac ? PowerReadACDefaultIndex(nullptr, scheme, &t.subgroup, &t.setting, &back)
                           : PowerReadDCDefaultIndex(nullptr, scheme, &t.subgroup, &t.setting, &back)) == ERROR_SUCCESS;
            }
            if (have && back != current && WritePowerIndex(scheme, t.subgroup, t.setting, ac, back)) ++changed;
        }
    }
    return changed;
}

bool ApplyProfileImpl(gui::Profile target, std::wstring& detail) {
    static std::mutex gate;
    std::lock_guard<std::mutex> lock(gate);
    const gui::Profile now = gui::ActiveProfile();
    DWORD flag = 0;
    const bool ppmApplied = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmApplied", flag) && flag != 0;
    flag = 0;
    const bool storageApplied = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"StorageApplied", flag) && flag != 0;

    GUID* active = nullptr;
    if (PowerGetActiveScheme(nullptr, &active) != ERROR_SUCCESS || !active) {
        detail = L"The active power plan could not be read, so the profile was not changed.";
        return false;
    }
    const GUID was = *active;
    LocalFree(active);

    std::wstring plan;
    if (target == gui::Profile::Balanced) {
        bool inPlace = false;
        if (now != gui::Profile::Balanced) {
            wchar_t text[64] = {};
            if (StringFromGUID2(was, text, _countof(text)) > 0) RegSetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"ProfileTunedPlan", text);
            GUID before{};
            std::wstring saved;
            const bool other = RegGetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmPreviousScheme", saved) &&
                               CLSIDFromString(saved.c_str(), &before) == NOERROR && PlanExists(before) && !IsEqualGUID(before, was);
            if (other && PowerSetActiveScheme(nullptr, &before) == ERROR_SUCCESS) plan = PlanName(before);
            else inPlace = true;
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ProfileInPlace", inPlace ? 1 : 0);
        } else {
            DWORD v = 0;
            inPlace = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"ProfileInPlace", v) && v != 0;
        }
        int changed = 0;
        GUID* current = nullptr;
        if (PowerGetActiveScheme(nullptr, &current) == ERROR_SUCCESS && current) {
            if (ppmApplied) changed += RelaxTable(current, kPpmTweaks, _countof(kPpmTweaks), L"Ppm", inPlace, GuardFlag(L"GuardPpm"));
            if (storageApplied)
                changed += RelaxTable(current, kStorageTweaks, _countof(kStorageTweaks), L"Pwr", inPlace, GuardFlag(L"GuardStorage"));
            if (changed) PowerSetActiveScheme(nullptr, current);
            LocalFree(current);
        }
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"Profile", 1);
        const int told = TellServiceProfile();
        if (told < 0) StopInstalledService();
        detail = L"Balanced. ";
        if (!plan.empty()) detail += L"Windows is back on the " + plan + L" power plan.";
        else if (changed) detail += L"The power plan has the values it had before the tune.";
        else detail += L"The power plan was not tuned, so it is unchanged.";
        if (told != 0) detail += L" The timer hold is released.";
    } else {
        if (now == gui::Profile::Balanced) {
            GUID tuned{};
            std::wstring saved;
            if (RegGetString(HKEY_LOCAL_MACHINE, kAppRegKey, L"ProfileTunedPlan", saved) &&
                CLSIDFromString(saved.c_str(), &tuned) == NOERROR && PlanExists(tuned) && !IsEqualGUID(tuned, was))
                PowerSetActiveScheme(nullptr, &tuned);
            GUID* current = nullptr;
            if (PowerGetActiveScheme(nullptr, &current) == ERROR_SUCCESS && current) {
                if (ppmApplied) WriteTableTargets(current, kPpmTweaks, _countof(kPpmTweaks));
                if (storageApplied) WriteTableTargets(current, kStorageTweaks, _countof(kStorageTweaks));
                PowerSetActiveScheme(nullptr, current);
                plan = PlanName(*current);
                LocalFree(current);
            }
        }
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"Profile", 0);
        const int told = TellServiceProfile();
        if (told < 0) StartServiceNamed(kServiceName);
        detail = L"Performance. ";
        if (ppmApplied || storageApplied) detail += plan.empty() ? L"The tuned power plan is active." : L"The tuned " + plan + L" power plan is active.";
        else detail += L"The power plan has not been tuned yet. Run CPU power to tune it.";
        if (told != 0) {
            detail += gui::LowPower() ? L" The timer stays with Windows because low power is selected."
                                      : L" The timer is held again.";
        }
    }
    LogLine(L"Profile: " + detail);
    return true;
}

// ---- GPU driver / Windows graphics tweaks --------------------------------
//
// Post-install settings from the usual NVIDIA/AMD gaming guides: HAGS, overlay
// off, NVIDIA DRS (power, filtering, VSync, low latency, rBAR, P2), NVIDIA
// adapter registry (DisableDynamicPstate), AMD ULPS/Anti-Lag, telemetry
// services. GPU Clean downloads the current vendor package and installs the
// display stack without the extra apps. MSI Afterburner and RivaTuner are
// installed by the GPU step, which runs the NVIDIA OC scanner and applies
// the saved curve at every logon. BIOS ReBAR still has to be done by hand.

constexpr wchar_t kDisplayClass[] =
    L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
constexpr wchar_t kGfxDrivers[] = L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers";
constexpr wchar_t kMmsGames[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games";

enum class GpuVendor { Any, Nvidia, Amd };

struct GpuTweak {
    const wchar_t* alias;
    const wchar_t* title;
    const wchar_t* why;
    const wchar_t* change;
    GpuVendor vendor;
    DWORD dwellMs;
    enum class Kind { RegDword, NvDrs, Service } kind;
    const wchar_t* regKey;     // HKLM path, or kDisplayClass for per-adapter
    const wchar_t* regName;
    DWORD target;
    unsigned nvId;
    const wchar_t* serviceName;
    bool perAdapter;
};

const GpuTweak kGpuTweaks[] = {
    {L"HAGS", L"hardware-accelerated GPU scheduling",
     L"HAGS lets the GPU's scheduling processor queue its own work instead of the CPU building "
     L"a command buffer for every submit. That cuts DPC/ISR time on the game thread. Takes effect "
     L"after the next reboot.",
     L"HwSchMode 1/unset  \u2192  2 (on)", GpuVendor::Any, 2000, GpuTweak::Kind::RegDword,
     kGfxDrivers, L"HwSchMode", 2, 0, nullptr, false},
    {L"GAMEDVR", L"Xbox Game DVR / capture",
     L"Game DVR hooks Present() to record clips. That overlay thread competes with the game for "
     L"the GPU. Off means the capture hook is gone.",
     L"AllowGameDVR  \u2192  0", GpuVendor::Any, 1600, GpuTweak::Kind::RegDword,
     L"SOFTWARE\\Policies\\Microsoft\\Windows\\GameDVR", L"AllowGameDVR", 0, 0, nullptr, false},
    {L"GAMEDVR2", L"Game DVR enabled flag",
     L"The per-user GameConfigStore copy of the same switch, so Settings UI and the policy agree.",
     L"GameDVR_Enabled  \u2192  0", GpuVendor::Any, 1400, GpuTweak::Kind::RegDword,
     L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled", 0, 0, nullptr, false},
    {L"GAMEMODE", L"Windows Game Mode",
     L"Game Mode parks SysMain and gives the foreground game a scheduling bias. Leave it on \u2014 "
     L"it is the opposite of an overlay.",
     L"AutoGameModeEnabled  \u2192  1", GpuVendor::Any, 1400, GpuTweak::Kind::RegDword,
     L"SOFTWARE\\Microsoft\\GameBar", L"AutoGameModeEnabled", 1, 0, nullptr, false},
    {L"MMGPU", L"Games multimedia GPU priority",
     L"The MMCSS Games task tells the GPU how important a game thread is. 8 is the maximum GPU "
     L"priority Windows exposes, so a competing decode/overlay cannot steal the queue.",
     L"GPU Priority  \u2192  8", GpuVendor::Any, 1500, GpuTweak::Kind::RegDword,
     kMmsGames, L"GPU Priority", 8, 0, nullptr, false},
    {L"MMPRIO", L"Games multimedia CPU priority",
     L"Matching CPU priority 6 (high) and the High scheduling category so the game thread is not "
     L"preempted by a background service mid-frame.",
     L"Priority  \u2192  6", GpuVendor::Any, 1400, GpuTweak::Kind::RegDword,
     kMmsGames, L"Priority", 6, 0, nullptr, false},

    {L"NV_DPS", L"NVIDIA disable dynamic P-state",
     L"Dynamic P-states drop the GPU into P2/P5 when the driver thinks the load is light, which "
     L"is how you get clock jitter at 300+ FPS. DisableDynamicPstate = 1 is the kernel-side "
     L"equivalent of CUDA Force P2 State = Off.",
     L"DisableDynamicPstate  \u2192  1", GpuVendor::Nvidia, 1800, GpuTweak::Kind::RegDword,
     kDisplayClass, L"DisableDynamicPstate", 1, 0, nullptr, true},
    {L"NV_PERFSRC", L"NVIDIA PerfLevelSrc (max performance)",
     L"0x2222 tells PowerMizer to prefer the maximum performance level on both AC and DC, matching "
     L"the control-panel 'Prefer maximum performance' global 3D setting.",
     L"PerfLevelSrc  \u2192  0x2222", GpuVendor::Nvidia, 1600, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PerfLevelSrc", 0x2222, 0, nullptr, true},
    {L"NV_PMIZER", L"NVIDIA PowerMizer",
     L"PowerMizer is the old clock-gating profile. Off (0) stops the driver from downclocking "
     L"between frames to save a few watts.",
     L"PowerMizerEnable  \u2192  0", GpuVendor::Nvidia, 1500, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PowerMizerEnable", 0, 0, nullptr, true},
    {L"NV_PMIZERAC", L"NVIDIA PowerMizer AC level",
     L"Level 1 is the highest performance bin PowerMizer will sit in while plugged in.",
     L"PowerMizerLevelAC  \u2192  1", GpuVendor::Nvidia, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PowerMizerLevelAC", 1, 0, nullptr, true},
    {L"NV_PMIZERLVL", L"NVIDIA PowerMizer level",
     L"The same highest bin, written on the level the driver reads when it is not looking at the AC copy.",
     L"PowerMizerLevel  \u2192  1", GpuVendor::Nvidia, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PowerMizerLevel", 1, 0, nullptr, true},
    {L"NV_PMIZERDC", L"NVIDIA PowerMizer battery level",
     L"Level 1 on battery as well, so unplugging does not open an idle bin the AC pin closed.",
     L"PowerMizerLevelDC  \u2192  1", GpuVendor::Nvidia, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PowerMizerLevelDC", 1, 0, nullptr, true},
    {L"NV_CORESLOW", L"NVIDIA core clock slowdown",
     L"Off. The core clock is not allowed to fall between frames.",
     L"EnableCoreSlowdown  \u2192  0", GpuVendor::Nvidia, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"EnableCoreSlowdown", 0, 0, nullptr, true},
    {L"NV_MEMSLOW", L"NVIDIA memory clock slowdown",
     L"Off. Memory clock stays up with the core, which is the other half of a card that never idles.",
     L"EnableMClkSlowdown  \u2192  0", GpuVendor::Nvidia, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"EnableMClkSlowdown", 0, 0, nullptr, true},
    {L"NV_HDCP", L"NVIDIA HDCP",
     L"HDCP session setup adds a handshake on some Present paths. Disabling it (RMHdcpKeyGlobZero) "
     L"is a common latency trim; protected streaming may then refuse to play.",
     L"RMHdcpKeyGlobZero  \u2192  1", GpuVendor::Nvidia, 1600, GpuTweak::Kind::RegDword,
     kDisplayClass, L"RMHdcpKeyGlobZero", 1, 0, nullptr, true},
    {L"NV_TELEMETRY", L"NVIDIA telemetry service",
     L"NvTelemetryContainer phones home and wakes periodically. Disabled so it cannot compete "
     L"with the game for CPU or the disk.",
     L"NvTelemetryContainer  \u2192  disabled", GpuVendor::Nvidia, 1600, GpuTweak::Kind::Service,
     nullptr, nullptr, 0, 0, L"NvTelemetryContainer", false},
    {L"NV_OPTIN", L"NVIDIA data collection opt-out",
     L"The control-panel telemetry preference, so a later driver install does not silently re-enable "
     L"the container.",
     L"OptInOrOutPreference  \u2192  0", GpuVendor::Nvidia, 1400, GpuTweak::Kind::RegDword,
     L"SOFTWARE\\NVIDIA Corporation\\NvControlPanel2\\Client", L"OptInOrOutPreference", 0, 0, nullptr, false},

    {L"NV_PWR", L"DRS power management mode",
     L"NVIDIA global 3D: Prefer maximum performance. The GPU stays in P0 instead of bouncing P-states "
     L"when the frame time dips.",
     L"0x1057EB71  \u2192  Prefer maximum performance", GpuVendor::Nvidia, 1800, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x1057EB71, nullptr, false},
    {L"NV_PWR2", L"DRS power management mode (legacy ID)",
     L"Older drivers used 0x1057E631 for the same switch. Written as well so either ID wins.",
     L"0x1057E631  \u2192  Prefer maximum performance", GpuVendor::Nvidia, 1400, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x1057E631, nullptr, false},
    {L"NV_TFQ", L"DRS texture filtering quality",
     L"High performance (0x14) biases the texture sampler toward speed. Image quality loss is small; "
     L"frame-time gain is free on most titles.",
     L"0x00CE2691  \u2192  High performance", GpuVendor::Nvidia, 1600, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 0x14, 0x00CE2691, nullptr, false},
    {L"NV_VSYNC", L"DRS vertical sync",
     L"Force off. VSync waits for the panel, adding up to a full refresh of input lag. G-Sync/FreeSync "
     L"still work; this only kills classic blocking VSync.",
     L"0x00A879CF  \u2192  Force off", GpuVendor::Nvidia, 1800, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 0x08416747, 0x00A879CF, nullptr, false},
    {L"NV_ULL", L"DRS ultra low latency",
     L"NVIDIA's pre-rendered frame cap. Ultra keeps at most one frame in the queue, which is the "
     L"lowest click-to-photon the driver will give you without Reflex.",
     L"0x10835000  \u2192  On", GpuVendor::Nvidia, 1600, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x10835000, nullptr, false},
    {L"NV_ULLCPL", L"DRS ultra low latency (control panel)",
     L"The control-panel facing copy of the same switch, set to Ultra so the UI and the driver agree.",
     L"0x0005F543  \u2192  Ultra", GpuVendor::Nvidia, 1400, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 2, 0x0005F543, nullptr, false},
    {L"NV_MPRF", L"DRS max pre-rendered frames",
     L"1 frame in the flip queue. Together with Ultra Low Latency this is the 'Prefer maximum "
     L"performance + low latency' control-panel pair.",
     L"0x007BA09E  \u2192  1", GpuVendor::Nvidia, 1500, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x007BA09E, nullptr, false},
    {L"NV_P2", L"DRS CUDA Force P2 State",
     L"Off. When On, CUDA/compute forces a lower P-state that also drags 3D clocks down during mixed "
     L"workloads (some overlays, browsers, capture).",
     L"0x50166C5E  \u2192  Off", GpuVendor::Nvidia, 1600, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 0, 0x50166C5E, nullptr, false},
    {L"NV_REBAR", L"DRS Resizable BAR",
     L"Enabled in the driver profile. The CPU can see the whole framebuffer at once instead of 256 MB "
     L"windows. BIOS Above 4G + ReBAR still has to be on for this to take effect.",
     L"0x000F00BA  \u2192  Enabled", GpuVendor::Nvidia, 1800, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x000F00BA, nullptr, false},
    {L"NV_THREAD", L"DRS threaded optimization",
     L"On. Lets the driver build command buffers on a worker thread so the game thread spends less "
     L"time in NvD3D.",
     L"0x20C1221E  \u2192  On", GpuVendor::Nvidia, 1500, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x20C1221E, nullptr, false},
    {L"NV_TRIPLE", L"DRS triple buffering",
     L"Off. Triple buffering adds a frame of latency when VSync is on; with VSync forced off it is "
     L"only extra memory traffic.",
     L"0x20FDD1F9  \u2192  Off", GpuVendor::Nvidia, 1400, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 0, 0x20FDD1F9, nullptr, false},
    {L"NV_ANSEL", L"DRS Ansel",
     L"Ansel photo mode injects a capture overlay. Off removes that hook from the Present path.",
     L"0x1075D972  \u2192  Off", GpuVendor::Nvidia, 1400, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 0, 0x1075D972, nullptr, false},
    {L"NV_SHADERCACHE", L"DRS shader cache",
     L"Keep the shader cache on. Compiling shaders mid-game is hitching; the cache is the opposite "
     L"of bloat.",
     L"0x00198FFF  \u2192  On", GpuVendor::Nvidia, 1400, GpuTweak::Kind::NvDrs,
     nullptr, nullptr, 1, 0x00198FFF, nullptr, false},

    {L"AMD_ULPS", L"AMD Ultra-Low Power State",
     L"ULPS powers the extra GPU down on multi-GPU / the iGPU-dGPU mux. The wake from ULPS is a "
     L"stutter. Off keeps the discrete GPU fully awake.",
     L"EnableUlps  \u2192  0", GpuVendor::Amd, 1600, GpuTweak::Kind::RegDword,
     kDisplayClass, L"EnableUlps", 0, 0, nullptr, true},
    {L"AMD_DELAG", L"AMD Radeon Anti-Lag",
     L"Anti-Lag limits the CPU from running too far ahead of the GPU, which is the AMD equivalent of "
     L"NVIDIA Low Latency. On.",
     L"KMD_DeLagEnabled  \u2192  1", GpuVendor::Amd, 1600, GpuTweak::Kind::RegDword,
     kDisplayClass, L"KMD_DeLagEnabled", 1, 0, nullptr, true},
    {L"AMD_PG", L"AMD DMA power gating",
     L"Power-gating the display DMA engine adds a wake latency on flips. Disabled for a stable "
     L"Present path.",
     L"DisableDrmdmaPowerGating  \u2192  1", GpuVendor::Amd, 1500, GpuTweak::Kind::RegDword,
     kDisplayClass, L"DisableDrmdmaPowerGating", 1, 0, nullptr, true},
    {L"AMD_PG2", L"AMD graphics power gating",
     L"Same idea for the graphics block: DisablePowerGating = 1 keeps the 3D pipe from dropping "
     L"into a gated idle between frames.",
     L"DisablePowerGating  \u2192  1", GpuVendor::Amd, 1500, GpuTweak::Kind::RegDword,
     kDisplayClass, L"DisablePowerGating", 1, 0, nullptr, true},
    {L"AMD_SLEEP", L"AMD SCLK deep sleep",
     L"PP_SclkDeepSleepDisable = 1 stops the shader clock from collapsing between draws, which is "
     L"a common source of 1% low dips on Radeon.",
     L"PP_SclkDeepSleepDisable  \u2192  1", GpuVendor::Amd, 1500, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PP_SclkDeepSleepDisable", 1, 0, nullptr, true},
    {L"AMD_MSLEEP", L"AMD memory clock deep sleep",
     L"PP_MclkDeepSleepDisable = 1 keeps the memory clock from collapsing at idle, so the card cannot "
     L"reach its lowest voltage.",
     L"PP_MclkDeepSleepDisable  \u2192  1", GpuVendor::Amd, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"PP_MclkDeepSleepDisable", 1, 0, nullptr, true},
    {L"AMD_STUTTER", L"AMD Stutter Mode",
     L"The driver's 'stutter mode' is a frame-pacing clamp that can add latency. 0 leaves pacing "
     L"to the game / DXGI.",
     L"StutterMode  \u2192  0", GpuVendor::Amd, 1400, GpuTweak::Kind::RegDword,
     kDisplayClass, L"StutterMode", 0, 0, nullptr, true},
};

struct LowGpu {
    const wchar_t* alias;
    DWORD value;
    const wchar_t* why;
    const wchar_t* change;
};

const LowGpu kLowGpu[] = {
    {L"NV_DPS", 0,
     L"Dynamic P-states stay on. The card can fall from its top clocks and voltage to the deepest idle bin on the desktop, and climb again when there is work.",
     L"DisableDynamicPstate  \u2192  0"},
    {L"NV_PERFSRC", 0x3333,
     L"0x3333 is adaptive on AC and on battery. The driver picks the level, including the lowest one, instead of being pinned to the maximum.",
     L"PerfLevelSrc  \u2192  0x3333"},
    {L"NV_PMIZER", 1,
     L"PowerMizer on is what lets the core and memory clocks and the voltage step down at idle.",
     L"PowerMizerEnable  \u2192  1"},
    {L"NV_PMIZERAC", 0,
     L"0 does not pin a bin while plugged in. Level 1 is the lock that holds the desktop at the top clocks.",
     L"PowerMizerLevelAC  \u2192  0"},
    {L"NV_PMIZERLVL", 0,
     L"The same unlocked level on the value the driver reads when it is not using the AC copy.",
     L"PowerMizerLevel  \u2192  0"},
    {L"NV_PMIZERDC", 0,
     L"Unlocked on battery too, so the idle bin is open either way.",
     L"PowerMizerLevelDC  \u2192  0"},
    {L"NV_CORESLOW", 1,
     L"On. The core clock is allowed to fall when the desktop is idle.",
     L"EnableCoreSlowdown  \u2192  1"},
    {L"NV_MEMSLOW", 1,
     L"On. Memory clock can fall with the core. Leaving it up holds voltage up with it.",
     L"EnableMClkSlowdown  \u2192  1"},
    {L"NV_PWR", 5,
     L"5 is Optimal power. That is the driver mode that uses the full range: lowest clocks and voltage at idle, and boost again under load. Prefer maximum performance is what pins P0.",
     L"0x1057EB71  \u2192  Optimal power"},
    {L"NV_PWR2", 5,
     L"The older setting id for the same switch, also Optimal power.",
     L"0x1057E631  \u2192  Optimal power"},
    {L"NV_P2", 0,
     L"Off. Forcing P2 pins one state, so the card cannot reach its deepest idle bin or rise through the whole range. Optimal power does that stepping itself.",
     L"0x50166C5E  \u2192  Off"},
    {L"NV_VSYNC", 0x47814940,
     L"Force on caps frames at the panel. An uncapped frame rate is the largest GPU power cost while something is on screen.",
     L"0x00A879CF  \u2192  Force on"},
    {L"NV_ULL", 0,
     L"Off. Ultra low latency keeps the GPU fed and awake.",
     L"0x10835000  \u2192  Off"},
    {L"NV_ULLCPL", 0,
     L"The control-panel copy of ultra low latency, Off, so the UI and the driver agree.",
     L"0x0005F543  \u2192  Off"},
    {L"AMD_ULPS", 1,
     L"Ultra-Low Power State lets an idle GPU power down.",
     L"EnableUlps  \u2192  1"},
    {L"AMD_PG", 0,
     L"0 allows display DMA power gating. 1 is what keeps that engine awake.",
     L"DisableDrmdmaPowerGating  \u2192  0"},
    {L"AMD_PG2", 0,
     L"0 allows the graphics pipe to power-gate between frames.",
     L"DisablePowerGating  \u2192  0"},
    {L"AMD_SLEEP", 0,
     L"0 allows the shader clock to deep-sleep when nothing is drawing.",
     L"PP_SclkDeepSleepDisable  \u2192  0"},
    {L"AMD_MSLEEP", 0,
     L"0 allows the memory clock to deep-sleep with the core, which is what lets voltage fall at idle.",
     L"PP_MclkDeepSleepDisable  \u2192  0"},
};

const LowGpu* FindLowGpu(const wchar_t* alias) {
    for (const auto& row : kLowGpu) {
        if (wcscmp(row.alias, alias) == 0) return &row;
    }
    return nullptr;
}

DWORD GpuTarget(const GpuTweak& t) {
    if (!gui::LowPower()) return t.target;
    const LowGpu* row = FindLowGpu(t.alias);
    return row ? row->value : t.target;
}

bool GpuPowerDiffers(const GpuTweak& t) { return FindLowGpu(t.alias) != nullptr; }

const wchar_t* GpuWhy(const GpuTweak& t) {
    if (!gui::LowPower()) return t.why;
    const LowGpu* row = FindLowGpu(t.alias);
    return row && row->why ? row->why : t.why;
}

const wchar_t* GpuChange(const GpuTweak& t) {
    if (!gui::LowPower()) return t.change;
    const LowGpu* row = FindLowGpu(t.alias);
    return row && row->change ? row->change : t.change;
}

void NoteGpuKept(const wchar_t* alias, bool kept) {
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuKeep_%s", alias).c_str(), kept ? 1 : 0);
}

bool GpuSettingKept(const wchar_t* alias) {
    DWORD value = 1;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuKeep_%s", alias).c_str(), value)) return true;
    return value != 0;
}

// ---- NVIDIA NVAPI DRS (already-installed nvapi64.dll) --------------------

using NvStatus = int;
using NvHandle = void*;
using NvQifn = void*(*)(unsigned);
using NvVoidFn = NvStatus(*)();
using NvSessionFn = NvStatus(*)(NvHandle*);
using NvSession1Fn = NvStatus(*)(NvHandle);
using NvProfileFn = NvStatus(*)(NvHandle, NvHandle*);
using NvSetFn = NvStatus(*)(NvHandle, NvHandle, void*);
using NvGetFn = NvStatus(*)(NvHandle, NvHandle, unsigned, void*);

#pragma pack(push, 8)
struct NvDrsSetting {
    unsigned version;
    unsigned short settingName[2048];
    unsigned settingId;
    int settingType;
    int settingLocation;
    unsigned isCurrentPredefined;
    unsigned isPredefinedValid;
    union {
        unsigned u32;
        unsigned char raw[4100];
    } current;
    union {
        unsigned u32;
        unsigned char raw[4100];
    } predefined;
};
#pragma pack(pop)

struct NvDrs {
    HMODULE mod = nullptr;
    NvHandle session = nullptr;
    NvHandle profile = nullptr;
    NvVoidFn initialize = nullptr, unload = nullptr;
    NvSessionFn createSession = nullptr;
    NvSession1Fn destroySession = nullptr, loadSettings = nullptr, saveSettings = nullptr;
    NvProfileFn getBaseProfile = nullptr;
    NvSetFn setSetting = nullptr;
    NvGetFn getSetting = nullptr;

    bool Open() {
        mod = LoadLibraryW(L"nvapi64.dll");
        if (!mod) return false;
        auto q = reinterpret_cast<NvQifn>(GetProcAddress(mod, "nvapi_QueryInterface"));
        if (!q) return false;
        initialize = reinterpret_cast<NvVoidFn>(q(0x0150E828));
        unload = reinterpret_cast<NvVoidFn>(q(0xD22BDD7E));
        createSession = reinterpret_cast<NvSessionFn>(q(0x0694D52E));
        destroySession = reinterpret_cast<NvSession1Fn>(q(0xDAD9CFF8));
        loadSettings = reinterpret_cast<NvSession1Fn>(q(0x375DBD6B));
        saveSettings = reinterpret_cast<NvSession1Fn>(q(0xFCBC7E14));
        getBaseProfile = reinterpret_cast<NvProfileFn>(q(0xDA8466A0));
        setSetting = reinterpret_cast<NvSetFn>(q(0x577DD202));
        getSetting = reinterpret_cast<NvGetFn>(q(0x73BF8338));
        if (!initialize || !createSession || !loadSettings || !getBaseProfile || !setSetting) return false;
        if (initialize() != 0) return false;
        if (createSession(&session) != 0) return false;
        if (loadSettings(session) != 0) return false;
        if (getBaseProfile(session, &profile) != 0) return false;
        return session && profile;
    }

    void Close(bool save) {
        if (save && saveSettings && session) saveSettings(session);
        if (destroySession && session) destroySession(session);
        if (unload) unload();
        if (mod) FreeLibrary(mod);
        session = profile = nullptr;
        mod = nullptr;
    }

    bool Get(unsigned id, DWORD& value) {
        if (!getSetting || !session || !profile) return false;
        NvDrsSetting s{};
        s.version = static_cast<unsigned>(sizeof(NvDrsSetting) | (1u << 16));
        s.settingId = id;
        if (getSetting(session, profile, id, &s) != 0) return false;
        value = s.current.u32;
        return true;
    }

    bool Set(unsigned id, DWORD value) {
        if (!setSetting || !session || !profile) return false;
        NvDrsSetting s{};
        s.version = static_cast<unsigned>(sizeof(NvDrsSetting) | (1u << 16));
        s.settingId = id;
        s.settingType = 0;  // DWORD
        s.current.u32 = value;
        return setSetting(session, profile, &s) == 0;
    }
};

bool AdapterIsVendor(const std::wstring& key, GpuVendor vendor) {
    wchar_t provider[256] = {}, desc[256] = {};
    DWORD psz = sizeof(provider), dsz = sizeof(desc);
    RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"ProviderName", RRF_RT_REG_SZ, nullptr, provider, &psz);
    RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"DriverDesc", RRF_RT_REG_SZ, nullptr, desc, &dsz);
    const bool nv = ContainsI(provider, L"NVIDIA") || ContainsI(desc, L"NVIDIA") || ContainsI(desc, L"GeForce") ||
                    ContainsI(desc, L"RTX") || ContainsI(desc, L"GTX") || ContainsI(desc, L"Quadro");
    const bool amd = ContainsI(provider, L"AMD") || ContainsI(provider, L"ATI") || ContainsI(desc, L"AMD") ||
                     ContainsI(desc, L"Radeon") || ContainsI(desc, L"Ryzen Graphics");
    if (vendor == GpuVendor::Nvidia) return nv;
    if (vendor == GpuVendor::Amd) return amd;
    return true;
}

std::vector<std::wstring> DisplayAdapterKeys(GpuVendor vendor) {
    std::vector<std::wstring> out;
    for (int i = 0; i < 32; ++i) {
        const std::wstring key = Format(L"%s\\%04d", kDisplayClass, i);
        wchar_t desc[256] = {};
        DWORD sz = sizeof(desc);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"DriverDesc", RRF_RT_REG_SZ, nullptr, desc, &sz) !=
            ERROR_SUCCESS) {
            continue;
        }
        if (AdapterIsVendor(key, vendor)) out.push_back(key);
    }
    return out;
}

gui::GpuProbeView ProbeGpu() {
    gui::GpuProbeView g;
    DWORD applied = 0;
    g.alreadyApplied = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GpuApplied", applied) && applied != 0;
    DWORD hags = 0;
    g.hagsOn = RegGetDword(HKEY_LOCAL_MACHINE, kGfxDrivers, L"HwSchMode", hags) && hags == 2;
    std::wstring names;
    for (int i = 0; i < 32; ++i) {
        const std::wstring key = Format(L"%s\\%04d", kDisplayClass, i);
        wchar_t desc[256] = {};
        DWORD sz = sizeof(desc);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"DriverDesc", RRF_RT_REG_SZ, nullptr, desc, &sz) !=
            ERROR_SUCCESS) {
            continue;
        }
        if (AdapterIsVendor(key, GpuVendor::Nvidia)) g.nvidia = true;
        if (AdapterIsVendor(key, GpuVendor::Amd)) g.amd = true;
        if (ContainsI(desc, L"Intel") || ContainsI(desc, L"Arc") || ContainsI(desc, L"UHD") ||
            ContainsI(desc, L"Iris")) {
            g.intel = true;
        }
        if (g.name.empty()) g.name = desc;
        if (!names.empty()) names += L" + ";
        names += desc;
    }
    if (g.name.empty()) g.name = L"no display adapter found";
    g.detail = names.empty() ? L"no PCI display adapters enumerated" : names;
    g.detail += g.hagsOn ? L"  \u00B7  HAGS on" : L"  \u00B7  HAGS off";
    if (g.nvidia) g.detail += L"  \u00B7  NVIDIA";
    if (g.amd) g.detail += L"  \u00B7  AMD";
    if (g.intel) g.detail += L"  \u00B7  Intel";
    return g;
}

void PrintGpuProbe(const gui::GpuProbeView& g) {
    Out(Format(L"GPU: %s", g.name.c_str()));
    Out(Format(L"  %s", g.detail.c_str()));
}

void BackupRegDword(const wchar_t* tag, const wchar_t* key, const wchar_t* name) {
    DWORD v = 0;
    const bool had = RegGetDword(HKEY_LOCAL_MACHINE, key, name, v);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_had", tag).c_str(), had ? 1 : 0);
    if (had) RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s", tag).c_str(), v);
    RegSetString(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_key", tag).c_str(), key);
    RegSetString(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_name", tag).c_str(), name);
}

bool WriteRegDwordTracked(const wchar_t* tag, const wchar_t* key, const wchar_t* name, DWORD value) {
    // A later run, including a switch to the other power mode, must not replace
    // the original value uninstall restores.
    DWORD had = 0;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_had", tag).c_str(), had)) BackupRegDword(tag, key, name);
    return RegSetDword(HKEY_LOCAL_MACHINE, key, name, value);
}

bool DisableServiceTracked(const wchar_t* name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_CHANGE_CONFIG | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    DWORD startType = SERVICE_NO_CHANGE;
    DWORD bytes = 0;
    QueryServiceConfigW(svc, nullptr, 0, &bytes);
    std::vector<unsigned char> buf(bytes ? bytes : 1);
    auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
    if (bytes && QueryServiceConfigW(svc, cfg, bytes, &bytes)) startType = cfg->dwStartType;
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuSvc_%s_start", name).c_str(), startType);
    SERVICE_STATUS ss{};
    ControlService(svc, SERVICE_CONTROL_STOP, &ss);
    const bool ok = ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, nullptr,
                                         nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) != 0;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

bool TweakApplies(const GpuTweak& t, const gui::GpuProbeView& g) {
    if (t.vendor == GpuVendor::Nvidia) return g.nvidia;
    if (t.vendor == GpuVendor::Amd) return g.amd;
    return true;
}

bool GpuRegistryHolds(const GpuTweak& t, DWORD want, bool& exposed) {
    exposed = false;
    if (t.perAdapter) {
        int readable = 0, matched = 0;
        for (const auto& key : DisplayAdapterKeys(t.vendor)) {
            DWORD value = 0;
            DWORD size = sizeof(value);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), t.regName, RRF_RT_REG_DWORD, nullptr, &value, &size) !=
                ERROR_SUCCESS)
                continue;
            ++readable;
            if (value == want) ++matched;
        }
        exposed = readable > 0;
        return exposed && matched == readable;
    }
    const bool userHive = t.regKey && (wcsstr(t.regKey, L"GameBar") || wcsstr(t.regKey, L"CurrentVersion\\GameDVR"));
    DWORD value = 0;
    DWORD size = sizeof(value);
    const HKEY root = userHive ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
    exposed = t.regKey && t.regName &&
              RegGetValueW(root, t.regKey, t.regName, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
    return exposed && value == want;
}

void RememberGpuReadback(const GpuTweak& t, DWORD want, NvDrs* nv, bool nvOk) {
    if (t.kind == GpuTweak::Kind::Service) return;
    bool exposed = false;
    bool held = false;
    if (t.kind == GpuTweak::Kind::RegDword) held = GpuRegistryHolds(t, want, exposed);
    else if (t.kind == GpuTweak::Kind::NvDrs && nv && nvOk) {
        DWORD now = 0;
        exposed = nv->Get(t.nvId, now);
        held = exposed && now == want;
    }
    if (!exposed) return;
    NoteGpuKept(t.alias, held);
    if (!held) Out(Format(L"    %s did not stay at the written value. It will not be applied again on its own.", t.alias));
}

bool ApplyGpuTweaks() {
    const gui::GpuProbeView probe = ProbeGpu();
    PrintGpuProbe(probe);

    Narrate(L"GPU driver optimization",
            gui::LowPower()
                ? L"HAGS and the overlay settings stay. The card is put back on dynamic clocks: Optimal power, "
                  L"PowerMizer unlocked, core and memory allowed to slow down, and the deepest idle bin open. "
                  L"It can sit at its lowest clocks and voltage on the desktop and rise again under load."
                : L"HAGS, overlays off, NVIDIA global 3D (max performance, high-performance filtering, "
                  L"VSync off, ultra low latency, ReBAR, P2 off) and AMD Anti-Lag / ULPS.");
    ReportPhase(L"GPU", L"writing Windows / driver graphics settings");
    Out(L"Applying GPU driver optimization tweaks.");

    std::vector<const GpuTweak*> plan;
    for (const auto& t : kGpuTweaks) {
        if (TweakApplies(t, probe)) plan.push_back(&t);
    }
    if (plan.empty()) {
        Err(L"No GPU tweaks apply to the adapters on this machine.");
        return false;
    }

    std::vector<gui::PpmStepView> steps;
    steps.reserve(plan.size());
    for (const auto* t : plan) {
        gui::PpmStepView s;
        s.alias = t->alias;
        s.title = t->title;
        s.why = GpuWhy(*t);
        s.change = GpuChange(*t);
        s.status = 0;
        steps.push_back(std::move(s));
    }
    PublishPpm(steps);
    Dwell(1600);

    NvDrs nv;
    const bool nvOk = probe.nvidia && nv.Open();
    if (probe.nvidia && !nvOk) {
        Out(L"  nvapi64.dll could not open a DRS session; NVIDIA control-panel (DRS) values "
            L"will be retried via registry only.");
    }

    int wrote = 0, failed = 0;
    for (size_t i = 0; i < plan.size(); ++i) {
        if (FeedCancelled()) {
            nv.Close(wrote > 0);
            return false;
        }
        const GpuTweak& t = *plan[i];
        const DWORD want = GpuTarget(t);
        steps[i].status = 1;
        PublishPpm(steps);
        Narrate(t.title, GpuWhy(t));
        ReportPhase(L"GPU", Format(L"%s  %s", t.alias, GpuChange(t)));
        Out(L"");
        Out(Format(L"  %s (%s)", t.title, t.alias));
        Out(Format(L"    %s", GpuWhy(t)));
        Out(Format(L"    %s", GpuChange(t)));
        Dwell(t.dwellMs);
        if (FeedCancelled()) {
            nv.Close(wrote > 0);
            return false;
        }

        bool ok = false;
        if (t.kind == GpuTweak::Kind::RegDword) {
            if (t.perAdapter) {
                const auto keys = DisplayAdapterKeys(t.vendor);
                int n = 0;
                for (size_t k = 0; k < keys.size(); ++k) {
                    const std::wstring tag = Format(L"%s_%02u", t.alias, static_cast<unsigned>(k));
                    if (WriteRegDwordTracked(tag.c_str(), keys[k].c_str(), t.regName, want)) ++n;
                }
                ok = n > 0;
                if (ok) Out(Format(L"    wrote on %d adapter key(s).", n));
            } else {
                HKEY hive = HKEY_LOCAL_MACHINE;
                const wchar_t* key = t.regKey;
                // Game Bar / GameDVR per-user copies also live under HKCU.
                if (key && wcsstr(key, L"GameBar")) {
                    BackupRegDword(t.alias, key, t.regName);
                    ok = RegSetDword(HKEY_CURRENT_USER, key, t.regName, want);
                    WriteRegDwordTracked(Format(L"%s_LM", t.alias).c_str(), key, t.regName, want);
                } else if (key && wcsstr(key, L"CurrentVersion\\GameDVR")) {
                    ok = RegSetDword(HKEY_CURRENT_USER, key, t.regName, want);
                    WriteRegDwordTracked(t.alias, key, t.regName, want);
                } else {
                    (void)hive;
                    ok = WriteRegDwordTracked(t.alias, key, t.regName, want);
                }
            }
        } else if (t.kind == GpuTweak::Kind::NvDrs) {
            DWORD prev = 0;
            const bool had = nvOk && nv.Get(t.nvId, prev);
            DWORD saved = 0;
            if (had && !RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X_had", t.nvId).c_str(), saved)) {
                RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X", t.nvId).c_str(), prev);
                RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X_had", t.nvId).c_str(), 1);
            }
            ok = nvOk && nv.Set(t.nvId, want);
            if (!ok) Out(L"    NVAPI SetSetting failed (driver too old, or this ID is not in the profile).");
        } else if (t.kind == GpuTweak::Kind::Service) {
            ok = DisableServiceTracked(t.serviceName);
            if (!ok) Out(L"    service not present (already gone, or this driver did not install it).");
            // Not-present telemetry is a success: the bloat is not running.
            if (!ok && t.serviceName) {
                SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
                SC_HANDLE svc = scm ? OpenServiceW(scm, t.serviceName, SERVICE_QUERY_STATUS) : nullptr;
                if (!svc) ok = true;
                if (svc) CloseServiceHandle(svc);
                if (scm) CloseServiceHandle(scm);
            }
        }

        if (ok) RememberGpuReadback(t, want, &nv, nvOk);
        steps[i].status = ok ? 2 : 3;
        PublishPpm(steps);
        if (ok) {
            Out(L"    written.");
            ++wrote;
        } else {
            ++failed;
        }
        Dwell(500);
    }

    nv.Close(wrote > 0);
    if (!wrote) {
        Err(L"No GPU setting could be written.");
        return false;
    }
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GpuApplied", 1);
    Narrate(L"GPU tweaks applied",
            Format(L"Wrote %d graphics setting(s)%s. Restart so HAGS and ReBAR take effect.",
                   wrote, failed ? Format(L", %d did not confirm", failed).c_str() : L""));
    Out(Format(L"Applied %d GPU tweak(s)%s. Reboot for HAGS / ReBAR. Uninstall restores the previous values.",
               wrote, failed ? Format(L", %d failed", failed).c_str() : L""));
    Dwell(1600);
    return true;
}

bool ApplyAfterburner() {
    Narrate(L"Afterburner",
            L"The Afterburner download and OC scan take about 30 minutes. MSI Afterburner and RivaTuner "
            L"are installed if they are missing. On an NVIDIA GPU the scanner starts on its own. The curve "
            L"is applied to the current settings, saved as profile 1, and applied at every logon.");
    ReportPhase(L"AFTERBURNER", L"download and scan, about 30 minutes");
    Out(L"Installing MSI Afterburner and RivaTuner, then scanning a startup overclock. This takes about 30 minutes.");
    std::wstring err;
    if (!gui::InstallAfterburner(g_feed, err)) {
        Err(err.empty() ? L"Afterburner did not install." : err);
        return false;
    }
    Out(L"Afterburner and RivaTuner apply profile 1 now and at every logon.");
    return true;
}

bool RestoreGpuTweaks() {
    gui::RemoveAfterburnerStartup();
    DWORD applied = 0;
    if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GpuApplied", applied) || !applied) return true;
    int restored = 0;

    NvDrs nv;
    const bool nvOk = nv.Open();
    for (const auto& t : kGpuTweaks) {
        if (t.kind == GpuTweak::Kind::NvDrs) {
            DWORD flag = 0, value = 0;
            if (nvOk &&
                RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X_had", t.nvId).c_str(), flag) &&
                flag &&
                RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X", t.nvId).c_str(), value)) {
                if (nv.Set(t.nvId, value)) ++restored;
            }
            continue;
        }
        if (t.kind == GpuTweak::Kind::Service && t.serviceName) {
            DWORD start = 0;
            if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuSvc_%s_start", t.serviceName).c_str(), start) &&
                start && start != SERVICE_DISABLED) {
                SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
                SC_HANDLE svc = scm ? OpenServiceW(scm, t.serviceName, SERVICE_CHANGE_CONFIG | SERVICE_START) : nullptr;
                if (svc) {
                    if (ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, start, SERVICE_NO_CHANGE, nullptr, nullptr,
                                             nullptr, nullptr, nullptr, nullptr, nullptr)) {
                        StartServiceW(svc, 0, nullptr);
                        ++restored;
                    }
                    CloseServiceHandle(svc);
                }
                if (scm) CloseServiceHandle(scm);
            }
            continue;
        }
        auto restoreOne = [&](const std::wstring& tag) {
            DWORD had = 0;
            if (!RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_had", tag.c_str()).c_str(), had)) return;
            std::wstring key, name;
            if (!RegGetString(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_key", tag.c_str()).c_str(), key)) return;
            if (!RegGetString(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s_name", tag.c_str()).c_str(), name)) return;
            if (had) {
                DWORD value = 0;
                if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"Gpu_%s", tag.c_str()).c_str(), value)) {
                    if (RegSetDword(HKEY_LOCAL_MACHINE, key.c_str(), name.c_str(), value)) ++restored;
                }
            } else {
                if (RegDeleteValueName(HKEY_LOCAL_MACHINE, key.c_str(), name.c_str())) ++restored;
            }
        };
        restoreOne(t.alias);
        restoreOne(Format(L"%s_LM", t.alias));
        for (unsigned k = 0; k < 32; ++k) restoreOne(Format(L"%s_%02u", t.alias, k));
    }
    nv.Close(true);
    Out(Format(L"Restored %d GPU setting(s) to their previous values.", restored));
    return true;
}

bool UninstallService() {
    bool ok = true;
    if (ServiceExists()) {
        Out(L"Stopping service...");
        StopInstalledService();
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        SC_HANDLE svc = scm ? OpenServiceW(scm, kServiceName, DELETE | SERVICE_QUERY_STATUS) : nullptr;
        if (svc) {
            if (!DeleteService(svc)) {
                Err(Format(L"DeleteService failed (error %lu).", GetLastError()));
                ok = false;
            }
            CloseServiceHandle(svc);
        }
        if (scm) CloseServiceHandle(scm);
    } else {
        Out(L"Service is not installed.");
    }

    DeleteServiceNamed(kLegacyServiceName);
    RunHiddenWait(L"C:\\Windows\\System32\\schtasks.exe", L"/Delete /F /TN \"Synchronus Guard\"", 15000);
    // The saved values belong to the tuned plan, so that plan has to be the active one before they go back.
    if (gui::ActiveProfile() == gui::Profile::Balanced) {
        std::wstring detail;
        ApplyProfileImpl(gui::Profile::Performance, detail);
    }
    RestorePpmTweaks();
    RestoreGpuTweaks();
    RestoreMemoryTweaks();
    RestoreStorageTweaks();
    const gui::StepIo io = MakeStepIo();
    gui::RestoreNetwork(&io);
    gui::RestoreAudio(&io);
    gui::RestoreGameSettings();

    // Restore GlobalTimerResolutionRequests to whatever it was before us.
    DWORD saved = 0, hadValue = 0, previous = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagSaved", saved) && saved) {
        RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagHadValue", hadValue);
        RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GlobalFlagPrevious", previous);
        if (hadValue) {
            RegSetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kGlobalFlagName, previous);
        } else {
            HKEY handle = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kKernelRegKey, 0, KEY_SET_VALUE, &handle) == ERROR_SUCCESS) {
                RegDeleteValueW(handle, kGlobalFlagName);
                RegCloseKey(handle);
            }
        }
        Out(L"Restored GlobalTimerResolutionRequests to its previous value "
            L"(reboot to revert the system-wide effect).");
    }
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kAppRegKey);

    // Remove the installed copy. If we *are* the installed copy we cannot
    // delete a running image; schedule it for the next reboot instead.
    const std::wstring installPath = GetInstallPath();
    if (EqualPath(GetExePath(), installPath)) {
        MoveFileExW(installPath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        Out(L"The running executable will be deleted on the next reboot.");
    } else if (GetFileAttributesW(installPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (DeleteFileW(installPath.c_str())) {
            RemoveDirectoryW(GetInstallDir().c_str());
            Out(Format(L"Removed %s", installPath.c_str()));
        } else {
            Err(Format(L"Could not delete %s (error %lu); delete it manually.",
                       installPath.c_str(), GetLastError()));
        }
    }
    HKEY run = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &run) == ERROR_SUCCESS) {
        RegDeleteValueW(run, L"Synchronus");
        RegCloseKey(run);
    }
    return ok;
}

// ---------------------------------------------------------------- benchmark

struct BenchmarkResult {
    ULONG winner = 0;          // this run's verified pick (0 = no safe choice)
    ULONG hold = 0;            // resolution to set: aggregate lowest after more than one run
    bool fromAggregate = false;
    Stats winnerStats{};       // back-to-back pattern
    Stats winnerIdleStats{};   // idle-gap pattern
    double winnerScore = 0;
    Stats baseline{};
    ULONG optimum = 0;         // best measured resolution (smoothed sweep score)
    ULONG boundary = 0;        // lowest resolution that never missed a tick (0 = none in range)
    ULONG margin = 0;          // safety margin applied above the optimum
    bool atRangeEnd = false;   // optimum sat on the last candidate: range may be too narrow
    std::wstring failure;      // why winner == 0
    std::wstring csvPath;
};

struct BenchmarkConfig {
    ULONG from = 0;            // 100-ns units; 0 = kernel fastest
    ULONG to = 0;              // 100-ns units; 0 = from + 1000 (+0.1 ms)
    ULONG step = 10;           // 100-ns units (0.001 ms)
    int samples = 150;         // high-fidelity reference; medium (the default) divides this by 8
    int passes = 3;
    int verifySamples = 1500;  // high-fidelity reference; medium divides this by 8
    ULONG margin = 0;          // 100-ns units; used only when marginSet
    bool marginSet = false;
};

constexpr double kSweepCleanLatePct = 0.5;    // <= 1 of 200 sweep samples may miss
constexpr double kVerifyCleanLatePct = 0.2;   // <= 3 of 1500 verification samples
constexpr ULONG kMinAutoMarginUnits = 50;     // 0.005 ms
constexpr ULONG kMaxAutoMarginUnits = 300;    // 0.030 ms
constexpr int kVerifyRounds = 10;

// Deterministic Fisher-Yates so a shuffled pass is reproducible.
void ShuffleOrder(std::vector<size_t>& order, uint32_t seed) {
    uint32_t state = seed * 2654435761u + 12345u;
    for (size_t i = order.size(); i > 1; --i) {
        state = state * 1664525u + 1013904223u;
        std::swap(order[i - 1], order[(state >> 8) % i]);
    }
}

std::wstring CsvStats(const Stats& s) {
    return Format(L"%lu,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.3f,%.5f,%d", static_cast<unsigned long>(s.n),
                  s.median, s.mean, s.stdev, s.p1, s.p95, s.p99, s.max, s.latePct, s.score, s.clean ? 1 : 0);
}

std::wstring CsvLine(const wchar_t* phase, const Candidate& c) {
    return Format(L"%s,%lu,%lu,%.4f,%s,%s,%.5f,%d,%lu,%lu\r\n", phase, c.requested, c.actual,
                  UnitsToMs(c.requested), CsvStats(c.loopStats).c_str(), CsvStats(c.idleStats).c_str(),
                  c.score, c.clean ? 1 : 0, static_cast<unsigned long>(c.dropped), c.interferer);
}

std::wstring CsvFileName() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return ProgramDataDir() + Format(L"\\benchmark-%04u%02u%02u-%02u%02u%02u.csv", st.wYear, st.wMonth,
                                     st.wDay, st.wHour, st.wMinute, st.wSecond);
}

void PublishTimingAggregate(const std::vector<Candidate>& sweep, const std::vector<Candidate>& verify) {
    std::vector<TimingSample> samples;
    auto push = [&](const Candidate& c) {
        if (c.loopStats.n < 2 && c.idleStats.n < 2) return;
        TimingSample s;
        s.requested = c.requested;
        s.loopN = static_cast<unsigned>(c.loopStats.n);
        s.loopMedian = c.loopStats.median;
        s.loopMean = c.loopStats.mean;
        s.loopStdev = c.loopStats.stdev;
        s.loopLate = c.loopStats.latePct;
        s.loopScore = c.loopStats.score;
        s.idleN = static_cast<unsigned>(c.idleStats.n);
        s.idleMedian = c.idleStats.median;
        s.idleMean = c.idleStats.mean;
        s.idleStdev = c.idleStats.stdev;
        s.idleLate = c.idleStats.latePct;
        s.idleScore = c.idleStats.score;
        s.score = c.score;
        samples.push_back(s);
    };
    for (const auto& c : sweep) push(c);
    for (const auto& c : verify) push(c);
    if (!samples.empty()) MergeTimingRun(ProgramDataDir(), samples);
}

void WriteCsv(const std::wstring& path, const std::vector<Candidate>& sweep,
              const std::vector<Candidate>& verify) {
    CreateDirectoryW(ProgramDataDir().c_str(), nullptr);
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const wchar_t* statCols[] = {L"n", L"median_ms", L"mean_ms", L"stdev_ms", L"p1_ms", L"p95_ms",
                                 L"p99_ms", L"max_ms", L"late_pct", L"score_ms", L"clean"};
    std::wstring header = L"phase,requested_units,actual_units,requested_ms";
    for (const wchar_t* prefix : {L"loop_", L"idle_"}) {
        for (const wchar_t* col : statCols) header += Format(L",%s%s", prefix, col);
    }
    header += L",score_ms,clean,dropped,interferer_units\r\n";
    std::string text = ToUtf8(header);
    for (const auto& c : sweep) text += ToUtf8(CsvLine(L"sweep", c));
    for (const auto& c : verify) text += ToUtf8(CsvLine(L"verify", c));
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

// Dense multi-pass sweep -> boundary + margin -> interleaved verification.
BenchmarkResult RunBenchmark(const BenchmarkConfig& cfg) {
    BenchmarkResult result;
    ULONG slowest = 0, fastest = 0, current = 0;
    if (!QueryResolutions(slowest, fastest, current)) {
        result.failure = L"NtQueryTimerResolution failed.";
        return result;
    }

    // ---- candidate grid -------------------------------------------------
    ULONG from = cfg.from ? cfg.from : fastest;
    ULONG to = cfg.to ? cfg.to : from + 1000;
    from = std::max(from, fastest);
    if (slowest) to = std::min(to, slowest);
    if (to <= from) to = from + cfg.step;
    std::vector<Candidate> sweep;
    for (ULONG r = from; r < to; r += cfg.step) sweep.push_back(Candidate{r});
    sweep.push_back(Candidate{to});
    const size_t count = sweep.size();

    // Per candidate per block: `samples` back-to-back + `samples/2` idle-gap.
    const int loopCount = cfg.samples;
    const int idleCount = std::max(cfg.samples / 2, 5);
    const int verifyLoop = cfg.verifySamples;
    const int verifyIdle = std::max(cfg.verifySamples / 2, 10);
    const double blockMs = loopCount * 1.15 + idleCount * (1.15 + 3.5) + 30.0;
    const double verifyBlockMs = verifyLoop * 1.15 + verifyIdle * (1.15 + 3.5) + kVerifyRounds * 30.0;
    const double sweepSeconds = static_cast<double>(count) * cfg.passes * blockMs / 1000.0;
    const double verifySeconds = 6.0 * verifyBlockMs / 1000.0;

    if (g_feed) {
        gui::SystemView sys;
        sys.fastest = fastest;
        sys.slowest = slowest;
        sys.current = current;
        sys.admin = IsAdmin();
        sys.serviceState = ServiceState();
        DWORD desired = 0;
        RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", desired);
        sys.serviceResolution = desired;
        g_feed->System(sys);
    }
    ReportPhase(L"SWEEP", Format(L"%.4f-%.4f ms in %.4f ms steps, %d pass%s",
                                 UnitsToMs(from), UnitsToMs(to), UnitsToMs(cfg.step), cfg.passes,
                                 cfg.passes == 1 ? L"" : L"es"));
    Narrate(L"Why timer resolution matters",
            L"Windows Sleep(1) waits for the next timer interrupt at least 1 ms away. The default clock "
            L"is ~15.6 ms, so Sleep(1) often wakes ~15 ms late. This step times real Sleep(1) calls across "
            L"finer periods and keeps the fastest setting for this machine.");

    Out(Format(L"Kernel timer range: fastest %.4f ms, slowest %.4f ms, system currently at %.4f ms",
               UnitsToMs(fastest), UnitsToMs(slowest), UnitsToMs(current)));
    Out(Format(L"Sweep: %.4f-%.4f ms in %.4f ms steps = %lu candidates x %d passes x (%d back-to-back + "
               L"%d idle-gap) samples = %lu Sleep(1) calls",
               UnitsToMs(from), UnitsToMs(to), UnitsToMs(cfg.step), static_cast<unsigned long>(count),
               cfg.passes, loopCount, idleCount,
               static_cast<unsigned long>(count * static_cast<size_t>(loopCount + idleCount) * cfg.passes)));
    Out(Format(L"Verification: up to 6 finalists x (%d + %d) samples, interleaved in %d rounds. "
               L"Estimated time ~%s",
               verifyLoop, verifyIdle, kVerifyRounds, FormatDuration(sweepSeconds + verifySeconds + 2).c_str()));
    if (current < to) {
        Out(Format(L"WARNING: some process already holds %.4f ms, inside the sweep range. "
                   L"Candidates it masks will be skipped; close games/browsers for a clean run.",
                   UnitsToMs(current)));
    }

    const std::wstring prio = RaiseBenchmarkPriority();
    Out(Format(L"Measurement priority: %s", prio.c_str()));
    if (g_feed) {
        gui::SystemView sys;
        ULONG cur = current;
        QueryResolutions(slowest, fastest, cur);
        sys.fastest = fastest;
        sys.slowest = slowest;
        sys.current = cur;
        sys.admin = IsAdmin();
        sys.serviceState = ServiceState();
        DWORD desired = 0;
        RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", desired);
        sys.serviceResolution = desired;
        sys.priority = prio;
        g_feed->System(sys);
    }
    DisablePowerThrottling();
    PublishSweep(sweep, -1);

    // ---- baseline -------------------------------------------------------
    {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        std::vector<double> samples;
        ReportPhase(L"BASELINE", L"Sleep(1) with nothing requested by this process");
        Narrate(L"Untuned baseline",
                L"Sleep(1) with no timer request \u2014 the ~15.6 ms default clock. Later scores are "
                L"compared against this overshoot.");
        Progress(L"Baseline (no request)...");
        for (int i = 0; i < 40; ++i) {
            if (FeedCancelled()) {
                result.failure = L"Cancelled.";
                return result;
            }
            double v = 0;
            TimeOneSleep(freq, 0, v, true);
            samples.push_back(v);
            Sleep(2);
        }
        ULONG reported = 0;
        QueryResolutions(slowest, fastest, reported);
        result.baseline = ComputeStats(samples, reported ? reported : slowest, 100.0, 2);
        if (g_feed) g_feed->Baseline(ViewOf(result.baseline), reported);
        ProgressEnd();
        Out(Format(L"\nBaseline, nothing requested by this process: Sleep(1) overshoot median %+0.4f ms "
                   L"(p99 %+0.4f) while the kernel reports %.4f ms",
                   result.baseline.median, result.baseline.p99, UnitsToMs(reported)));
        if (reported < slowest && result.baseline.median > UnitsToMs(reported) * 2) {
            Out(L"  (another process requested that resolution; since Windows 10 2004 requests are "
                L"per-process, so this process still waits at the default until it asks itself)");
        }
    }

    // ---- dense sweep, several passes in different orders ----------------
    const ULONGLONG t0 = GetTickCount64();
    std::vector<size_t> order(count);
    for (size_t i = 0; i < count; ++i) order[i] = i;
    for (int pass = 0; pass < cfg.passes; ++pass) {
        const wchar_t* orderName = L"ascending";
        if (pass % 3 == 1) {
            std::reverse(order.begin(), order.end());
            orderName = L"descending";
        } else if (pass % 3 == 2) {
            std::sort(order.begin(), order.end());
            ShuffleOrder(order, static_cast<uint32_t>(pass));
            orderName = L"shuffled";
        } else {
            std::sort(order.begin(), order.end());
        }

        ULONG preexisting = 0;
        QueryResolutions(slowest, fastest, preexisting);
        PublishSweep(sweep, -1, -1, -1, -1, 0, nullptr, pass + 1, cfg.passes, 0);

        for (size_t k = 0; k < count; ++k) {
            Candidate& c = sweep[order[k]];
            const double elapsed = static_cast<double>(GetTickCount64() - t0) / 1000.0;
            const double done = static_cast<double>(pass) * static_cast<double>(count) + static_cast<double>(k);
            const double total = static_cast<double>(cfg.passes) * static_cast<double>(count);
            const double eta = done > 0 ? elapsed * (total - done) / done : sweepSeconds;
            const double sweepShare = sweepSeconds / (sweepSeconds + verifySeconds + 1.0);
            const double frac = (done / total) * sweepShare;
            ReportProgress(frac, elapsed, eta,
                           Format(L"Sweep pass %d/%d (%s)  %.4f ms  [%lu/%lu]  elapsed %s  remaining ~%s",
                                  pass + 1, cfg.passes, orderName, UnitsToMs(c.requested),
                                  static_cast<unsigned long>(k + 1), static_cast<unsigned long>(count),
                                  FormatDuration(elapsed).c_str(), FormatDuration(eta).c_str()));
            ReportPhase(L"SWEEP", Format(L"pass %d/%d (%s)  %.4f ms", pass + 1, cfg.passes, orderName,
                                         UnitsToMs(c.requested)));
            {
                const double r = UnitsToMs(c.requested);
                const double expected = std::max(0.0, 2.0 * r - 1.0);
                Narrate(Format(L"Trying %.4f ms  \u00B7  pass %d/%d %s", r, pass + 1, cfg.passes, orderName),
                        Format(L"Sleep(1) waits for the first interrupt at this period that is at least 1 ms away "
                               L"\u2014 typically %+0.3f ms late. A miss (C-state exit or a long DPC) waits one extra "
                               L"tick. Finer is not always faster: 0.50 ms often misses more ticks than ~0.52\u20130.56 ms. "
                               L"Score = mean + stdev of that overshoot. Lower and tighter is less lag.",
                               expected));
            }
            if (FeedCancelled()) {
                result.failure = L"Cancelled.";
                return result;
            }
            if (MeasureBlock(c, loopCount, idleCount, preexisting) != SampleStatus::Ok) ++c.skippedPasses;
            if (FeedCancelled()) {
                result.failure = L"Cancelled.";
                return result;
            }
            ComputeCandidateStats(c, kSweepCleanLatePct, static_cast<size_t>(loopCount));
            PublishSweep(sweep, static_cast<int>(order[k]), -1, -1, -1, 0, nullptr, pass + 1, cfg.passes,
                         static_cast<int>(k + 1));
        }
    }
    ProgressEnd();

    size_t droppedTotal = 0;
    for (auto& c : sweep) {
        ComputeCandidateStats(c, kSweepCleanLatePct, static_cast<size_t>(loopCount));
        droppedTotal += c.dropped;
    }

    // ---- analysis -----------------------------------------------------------
    auto hasData = [&](size_t i) { return i < count && sweep[i].HasData(); };

    // Measured optimum: lowest score, smoothed over the +-2 neighbouring
    // grid points so a lucky or unlucky run of samples cannot crown an
    // outlier. Ties go to the longer period.
    std::vector<double> smooth(count, 1e9);
    for (size_t i = 0; i < count; ++i) {
        if (!hasData(i)) continue;
        double sum = 0;
        int n = 0;
        for (size_t j = (i >= 2 ? i - 2 : 0); j <= i + 2 && j < count; ++j) {
            if (!hasData(j)) continue;
            sum += sweep[j].score;
            ++n;
        }
        smooth[i] = sum / n;
    }
    size_t bestIdx = count;
    for (size_t i = 0; i < count; ++i) {
        if (smooth[i] < 1e9 && (bestIdx == count || smooth[i] <= smooth[bestIdx])) bestIdx = i;
    }

    // Optional: the first resolution that never misses a tick ("clean" and
    // in the fast cluster, so a candidate that misses *every* tick cannot
    // pose as clean). Exists on quiet systems; absent when wake-up latency
    // is high enough that every resolution misses some ticks.
    double bestCleanMedian = 1e9;
    for (const auto& c : sweep) {
        if (c.HasData() && c.clean) bestCleanMedian = std::min(bestCleanMedian, c.loopStats.median);
    }
    auto cleanLow = [&](size_t i) {
        return hasData(i) && sweep[i].clean &&
               sweep[i].loopStats.median <= bestCleanMedian + UnitsToMs(sweep[i].requested) / 2.0;
    };
    size_t boundaryIdx = count;
    for (size_t i = 0; i < count; ++i) {
        bool stable = cleanLow(i);
        for (size_t j = i + 1; stable && j < std::min(i + 3, count); ++j) stable = cleanLow(j);
        if (stable) {
            boundaryIdx = i;
            break;
        }
    }
    size_t lastMissIdx = count;
    if (boundaryIdx != count) {
        for (size_t i = boundaryIdx; i-- > 0;) {
            if (hasData(i) && !cleanLow(i)) {
                lastMissIdx = i;
                break;
            }
        }
    }

    Out(Format(L"\nSweep results, %d passes merged. Overshoot is ms beyond the requested 1 ms; late%% = share "
               L"of samples that missed a tick (slept > median + half a tick); score = mean + stdev "
               L"averaged over both patterns:", cfg.passes));
    PrintTableHeader();
    size_t skipped = 0;
    for (size_t i = 0; i < count; ++i) {
        const Candidate& c = sweep[i];
        if (!c.HasData()) ++skipped;
        std::wstring note;
        if (i == bestIdx) note = L"<- best measured (smoothed)";
        if (i == boundaryIdx) note += L" <- first resolution that never misses a tick";
        if (c.skippedPasses && hasData(i)) note += Format(L" (%d pass(es) skipped)", c.skippedPasses);
        PrintRow(c, note);
    }
    if (skipped) {
        Out(Format(L"WARNING: %lu candidate(s) could not be measured because another process held a finer "
                   L"resolution for the whole run.", static_cast<unsigned long>(skipped)));
    }
    if (droppedTotal) {
        Out(Format(L"NOTE: %lu sample(s) were discarded because another process changed the clock while they "
                   L"were being taken.", static_cast<unsigned long>(droppedTotal)));
    }

    result.csvPath = CsvFileName();

    if (bestIdx == count) {
        result.failure = L"No candidate could be measured (another process held the clock for the whole "
                         L"run). Close it, or stop the Synchronus service, and re-run.";
        PublishTimingAggregate(sweep, {});
        WriteCsv(result.csvPath, sweep, {});
        return result;
    }

    const ULONG optimum = sweep[bestIdx].requested;
    result.optimum = optimum;
    result.atRangeEnd = bestIdx + 1 == count;
    if (boundaryIdx != count) result.boundary = sweep[boundaryIdx].requested;

    // Safety margin above the measured optimum: a load-induced increase in
    // wake-up latency shifts every curve towards longer periods, so sit a
    // little to the right of the measured minimum. Cheap: the mean rises by
    // only ~2 us per 1 us of period. When a clean boundary exists, the width
    // of its transition band is the natural measure of how jittery the edge
    // is; otherwise use the minimum.
    ULONG transition = 0;
    if (boundaryIdx != count && lastMissIdx != count) {
        transition = sweep[boundaryIdx].requested - sweep[lastMissIdx].requested;
    }
    const ULONG margin = cfg.marginSet
                             ? cfg.margin
                             : std::min(kMaxAutoMarginUnits, std::max(kMinAutoMarginUnits, transition));
    size_t targetIdx = count - 1;
    for (size_t i = bestIdx; i < count; ++i) {
        if (hasData(i) && sweep[i].requested >= optimum + margin) {
            targetIdx = i;
            break;
        }
    }
    if (!hasData(targetIdx)) targetIdx = bestIdx;
    const ULONG target = sweep[targetIdx].requested;

    Out(Format(L"\nBest measured: %.4f ms (smoothed score %.4f ms).", UnitsToMs(optimum), smooth[bestIdx]));
    if (boundaryIdx != count) {
        Out(Format(L"First resolution that never missed a tick: %.4f ms%s.", UnitsToMs(result.boundary),
                   lastMissIdx != count
                       ? Format(L" (last misses at %.4f ms; transition %.4f ms wide)",
                                UnitsToMs(sweep[lastMissIdx].requested), UnitsToMs(transition)).c_str()
                       : L" (no misses anywhere in the range)"));
    } else {
        Out(L"Every resolution in the range missed some ticks: wake-up latency on this system "
            L"(C-state exit, DPCs) sometimes exceeds the slack 2R - 1 ms, so the score weighs each "
            L"candidate's miss rate against its base overshoot.");
    }
    if (result.atRangeEnd) {
        Out(Format(L"NOTE: the optimum sits on the last candidate; it may lie beyond the range. Re-run with "
                   L"--to %lu to check.", to + 1000));
    }
    Out(Format(L"Safety margin: +%.4f ms%s -> target %.4f ms", UnitsToMs(margin),
               cfg.marginSet ? L" (--margin)"
                             : (transition > kMinAutoMarginUnits ? L" (= transition width)" : L" (minimum)"),
               UnitsToMs(target)));
    PublishSweep(sweep, -1, static_cast<int>(bestIdx),
                 boundaryIdx == count ? -1 : static_cast<int>(boundaryIdx), static_cast<int>(targetIdx), margin,
                 &smooth);
    if (!cfg.marginSet && transition > kMaxAutoMarginUnits) {
        Out(L"WARNING: the transition band is unusually wide (noisy system?); the automatic margin was "
            L"capped. Re-run on an idle system or set --margin explicitly.");
    }

    // ---- finalists ------------------------------------------------------------
    std::vector<size_t> finalistIdx;
    auto addFinalist = [&](size_t i) {
        if (hasData(i) && std::find(finalistIdx.begin(), finalistIdx.end(), i) == finalistIdx.end()) {
            finalistIdx.push_back(i);
        }
    };
    addFinalist(targetIdx);
    addFinalist(bestIdx);
    addFinalist(targetIdx + 1);
    if (bestIdx > 0) addFinalist(bestIdx - 1);      // evidence: the edge below the optimum
    if (boundaryIdx != count) addFinalist(boundaryIdx);
    std::vector<size_t> ranked;
    for (size_t i = 0; i < count; ++i) if (hasData(i)) ranked.push_back(i);
    std::sort(ranked.begin(), ranked.end(), [&](size_t a, size_t b) {
        if (sweep[a].score != sweep[b].score) return sweep[a].score < sweep[b].score;
        return sweep[a].requested > sweep[b].requested;
    });
    for (size_t i = 0; i < ranked.size() && finalistIdx.size() < 6; ++i) addFinalist(ranked[i]);
    std::sort(finalistIdx.begin(), finalistIdx.end());

    std::vector<Candidate> verify;
    for (size_t i : finalistIdx) verify.push_back(Candidate{sweep[i].requested});

    // ---- interleaved verification -----------------------------------------
    const int loopBlock = (verifyLoop + kVerifyRounds - 1) / kVerifyRounds;
    const int idleBlock = (verifyIdle + kVerifyRounds - 1) / kVerifyRounds;
    Out(Format(L"\nVerification: %lu finalists x (%d back-to-back + %d idle-gap) samples, interleaved in %d "
               L"rounds so they see identical conditions:", static_cast<unsigned long>(verify.size()),
               loopBlock * kVerifyRounds, idleBlock * kVerifyRounds, kVerifyRounds));
    ReportPhase(L"VERIFICATION", Format(L"%lu finalists, %d interleaved rounds",
                                        static_cast<unsigned long>(verify.size()), kVerifyRounds));
    Narrate(L"Interleaved verification",
            L"Candidates take turns in the same round so background noise hits them equally. Only a "
            L"period at or above the safety margin can be installed.");
    PublishVerify(verify, -1, target);
    const ULONGLONG t1 = GetTickCount64();
    const double sweepShare = sweepSeconds / (sweepSeconds + verifySeconds + 1.0);
    for (int round = 0; round < kVerifyRounds; ++round) {
        ULONG preexisting = 0;
        QueryResolutions(slowest, fastest, preexisting);
        for (size_t k = 0; k < verify.size(); ++k) {
            const size_t vi = (k + static_cast<size_t>(round)) % verify.size();
            Candidate& c = verify[vi];
            const double elapsed = static_cast<double>(GetTickCount64() - t1) / 1000.0;
            const double remaining = round > 0 ? elapsed * (kVerifyRounds - round) / round : verifySeconds;
            ReportProgress(sweepShare + (1.0 - sweepShare) * (static_cast<double>(round) / kVerifyRounds),
                           elapsed, remaining,
                           Format(L"Verification round %d/%d  %.4f ms  elapsed %s  remaining ~%s", round + 1,
                                  kVerifyRounds, UnitsToMs(c.requested), FormatDuration(elapsed).c_str(),
                                  FormatDuration(remaining).c_str()));
            ReportPhase(L"VERIFICATION", Format(L"round %d/%d  %.4f ms", round + 1, kVerifyRounds,
                                                UnitsToMs(c.requested)));
            Narrate(Format(L"Verifying %.4f ms  \u00B7  round %d/%d", UnitsToMs(c.requested), round + 1,
                           kVerifyRounds),
                    L"Same Sleep(1) measurement, but every finalist sees identical conditions this round. "
                    L"We will install the lowest-score eligible period (ties prefer the longer one \u2014 "
                    L"fewer wake-ups, more headroom).");
            if (FeedCancelled()) {
                result.failure = L"Cancelled.";
                return result;
            }
            if (MeasureBlock(c, loopBlock, idleBlock, preexisting) != SampleStatus::Ok) ++c.skippedPasses;
            ComputeCandidateStats(c, kVerifyCleanLatePct, static_cast<size_t>(verifyLoop) / 2);
            PublishVerify(verify, static_cast<int>(vi), target);
        }
    }
    ProgressEnd();
    for (auto& c : verify) {
        ComputeCandidateStats(c, kVerifyCleanLatePct, static_cast<size_t>(verifyLoop) / 2);
    }

    // ---- final selection ------------------------------------------------------
    // Only finalists at or above the margin target are eligible; the ones
    // below were verified as evidence. Among the eligible, take the lowest
    // verified score, then prefer the longest period whose score is within
    // 3% of it (indistinguishable, fewer wake-ups, more headroom).
    const Candidate* chosen = nullptr;
    for (const auto& c : verify) {
        if (!c.HasData() || c.requested < target) continue;
        if (!chosen || c.score < chosen->score) chosen = &c;
    }
    if (!chosen) {
        for (const auto& c : verify) {
            if (c.HasData() && (!chosen || c.score < chosen->score)) chosen = &c;
        }
    }
    if (chosen) {
        for (const auto& c : verify) {
            if (c.HasData() && c.requested > chosen->requested && c.requested >= target &&
                c.score <= chosen->score * 1.03) {
                chosen = &c;
            }
        }
    }

    PrintTableHeader();
    for (const auto& c : verify) {
        std::wstring note;
        if (c.requested < target) note = L"below margin target (evidence only)";
        if (c.requested == optimum) note = L"best measured in sweep";
        if (chosen && c.requested == chosen->requested) note = L"<- SELECTED";
        PrintRow(c, note);
    }
    PublishTimingAggregate(sweep, verify);
    WriteCsv(result.csvPath, sweep, verify);

    if (!chosen) {
        result.failure = L"Verification could not measure any finalist (another process took the clock). "
                         L"Close it and re-run.";
        return result;
    }

    result.winner = chosen->requested;
    result.winnerStats = chosen->loopStats;
    result.winnerIdleStats = chosen->idleStats;
    result.winnerScore = chosen->score;
    result.margin = chosen->requested >= optimum ? chosen->requested - optimum : 0;
    const AggregateHold aggregate = AggregateHoldPick(ProgramDataDir());
    result.hold = aggregate.requested ? aggregate.requested : result.winner;
    result.fromAggregate = aggregate.requested != 0;
    if (result.hold != result.winner) {
        NoteTuneEvent(ProgramDataDir(), L"Timer",
                      Format(L"this run %.4f ms, score %.4f; holding %.4f ms, lowest aggregate score across %u runs",
                             UnitsToMs(result.winner), result.winnerScore, UnitsToMs(result.hold), aggregate.runs));
        Narrate(L"Winner chosen",
                Format(L"This run verified %.4f ms. %u runs are saved, so the timer is set to %.4f ms, "
                       L"the lowest aggregate score.",
                       UnitsToMs(result.winner), aggregate.runs, UnitsToMs(result.hold)));
    } else {
        NoteTuneEvent(ProgramDataDir(), L"Timer",
                      Format(L"winner %.4f ms, score %.4f, %u intervals", UnitsToMs(result.winner), result.winnerScore,
                             static_cast<unsigned>(sweep.size())));
        Narrate(L"Winner chosen",
                Format(L"%.4f ms is the fastest verified resolution on this machine "
                       L"(best measured %.4f ms + %.4f ms margin).",
                       UnitsToMs(result.winner), UnitsToMs(result.optimum), UnitsToMs(result.margin)));
    }
    return result;
}

void PrintBenchmarkSummary(const BenchmarkResult& r) {
    const Stats& s = r.winnerStats;
    const Stats& d = r.winnerIdleStats;
    Out(Format(L"\nSelected: %lu (%.4f ms), score %.4f ms", r.winner, UnitsToMs(r.winner), r.winnerScore));
    Out(Format(L"  back-to-back Sleep(1): overshoot median %+0.4f ms, mean %+0.4f, stdev %0.4f, p99 %+0.4f; "
               L"%lu of %lu samples (%.2f%%) slept one tick longer",
               s.median, s.mean, s.stdev, s.p99, static_cast<unsigned long>(s.late),
               static_cast<unsigned long>(s.n), s.latePct));
    Out(Format(L"  after 2-5 ms idle:     overshoot median %+0.4f ms, mean %+0.4f, stdev %0.4f, p99 %+0.4f; "
               L"%lu of %lu samples (%.2f%%) slept one tick longer",
               d.median, d.mean, d.stdev, d.p99, static_cast<unsigned long>(d.late),
               static_cast<unsigned long>(d.n), d.latePct));
    Out(Format(L"  = best measured resolution (%.4f ms) + %.4f ms safety margin", UnitsToMs(r.optimum),
               UnitsToMs(r.margin)));
    if (r.hold && r.winner && r.hold != r.winner) {
        Out(Format(L"  timer to set: %.4f ms, the lowest aggregate score (this run selected %.4f ms)",
                   UnitsToMs(r.hold), UnitsToMs(r.winner)));
    }
    if (r.boundary) {
        Out(Format(L"  first resolution that never missed a tick: %.4f ms", UnitsToMs(r.boundary)));
    } else {
        Out(L"  no resolution in the range was free of missed ticks; misses are wake-up latency (deep "
            L"C-states, long DPCs) exceeding the slack 2R - 1 ms. A High Performance power plan or "
            L"disabling deep C-states in firmware usually lowers the miss rate.");
    }
    if (r.baseline.n > 0) {
        Out(Format(L"  vs %+0.4f ms median overshoot with no resolution requested", r.baseline.median));
    }
    if (!r.csvPath.empty()) Out(Format(L"  per-candidate data: %s", r.csvPath.c_str()));
}

// ---------------------------------------------------------------- commands

void PrintHelp() {
    wprintf(
        L"Synchronus %s - timer resolution, CPU/GPU/memory/storage latency tuning\n"
        L"Software of %s  \u00B7  %s\n"
        L"GPLv3 - timer core based on https://github.com/amitxv/TimerResolution\n\n"
        L"Usage:\n"
        L"  Synchronus.exe                       Open the GUI: named-step tuning workflow.\n"
        L"  Synchronus.exe --cli                 The same default flow in a console (no GUI).\n"
        L"  Synchronus.exe --gui                 Force the GUI (default when no command is given).\n"
        L"  Synchronus.exe --benchmark           Benchmark only; does not install. If the\n"
        L"                                       service starts again and more than one run\n"
        L"                                       is saved, it holds the lowest aggregate score.\n"
        L"  Synchronus.exe --install             Benchmark + install/update the service.\n"
        L"                                       After more than one saved run, install\n"
        L"                                       uses the lowest aggregate score.\n"
        L"      [--resolution N]                 Skip the benchmark; use N (100-ns units,\n"
        L"                                       e.g. 5070 = 0.507 ms).\n"
        L"  Benchmark tuning (0.50-0.60 ms in 0.001 ms steps):\n"
        L"      --fidelity low|medium|high       Wakes timed at each interval. Default\n"
        L"                                       medium is 1/8 of high: 18 back-to-back\n"
        L"                                       per pass, half as many after an idle gap,\n"
        L"                                       3 passes, verify 187. About 35 seconds.\n"
        L"                                       High is 150 / 3 passes / verify 1500,\n"
        L"                                       about 3 min 20 s. Low is 8 samples,\n"
        L"                                       1 pass, verify 100, about 10 seconds.\n"
        L"      --from N / --to N                Sweep range in 100-ns units\n"
        L"                                       (default: kernel fastest .. +1000).\n"
        L"      --step N                         Grid step in 100-ns units (default 10).\n"
        L"      --samples N                      Back-to-back Sleep(1) samples per candidate per\n"
        L"                                       pass; half as many idle-gap samples are added.\n"
        L"                                       Overrides --fidelity for this count.\n"
        L"      --passes N                       Sweep passes, each in a different order.\n"
        L"                                       Overrides --fidelity (default 3, or 1 on low).\n"
        L"      --verify N                       Samples per finalist in the interleaved\n"
        L"                                       verification. Overrides --fidelity.\n"
        L"      --margin N                       Safety margin above the boundary in 100-ns\n"
        L"                                       units (default: auto, >= 50 = 0.005 ms).\n"
        L"      --quick                          Coarse preview (~20 s): step 20, 1 pass,\n"
        L"                                       30 samples, verify 300.\n"
        L"  Synchronus.exe --apply               Hold a resolution in this console until\n"
        L"      [--resolution N]                 Ctrl+C (default: kernel fastest). One-off,\n"
        L"                                       nothing is installed.\n"
        L"  Synchronus.exe --status              Show installed/current resolution state.\n"
        L"  Synchronus.exe --health              Read-only check of applied settings.\n"
        L"  Synchronus.exe --guard               Re-apply hardened settings. Used by the startup guard.\n"
        L"  Synchronus.exe --self-test           Check the health-status rules. Changes nothing.\n"
        L"  Synchronus.exe --stop                Stop the service (keeps it installed).\n"
        L"  Synchronus.exe --start               Start the installed service.\n"
        L"  Synchronus.exe --uninstall           Remove the service and restore tweaks.\n"
        L"  Synchronus.exe --apply-prepare       Create a System Restore point only.\n"
        L"  Synchronus.exe --apply-ppm           Apply processor-power (PPM) tweaks only.\n"
        L"      --ppm                            Force them even if turbo/PBO is detected.\n"
        L"      --no-ppm                         Skip the CPU Tune step.\n"
        L"  Synchronus.exe --apply-gpu           Apply GPU driver / Windows graphics tweaks only.\n"
        L"      --gpu                            Force the GPU Config step.\n"
        L"      --no-gpu                         Skip the GPU Config step.\n"
        L"  Synchronus.exe --apply-afterburner  Install Afterburner and RivaTuner, scan, and\n"
        L"                                       apply the overclock at every logon. This step only.\n"
        L"      --afterburner                    Force that step in the full flow.\n"
        L"      --no-afterburner                 Skip the Afterburner step.\n"
        L"  Synchronus.exe --apply-memory        Pagefile + disable memory compression only.\n"
        L"  Synchronus.exe --apply-storage       PCIe/USB/disk/TRIM/SysMain tweaks only.\n"
        L"  Synchronus.exe --apply-network       Adapter power saving and interrupt moderation off,\n"
        L"                                       Windows Update sharing off. Live after a restart.\n"
        L"  Synchronus.exe --apply-audio         Audio enhancements off on the connected devices.\n"
        L"      --audio                          Include the Audio step in the full flow.\n"
        L"  Synchronus.exe --restore-network     Put the network settings back.\n"
        L"  Synchronus.exe --restore-audio       Put the audio enhancements back.\n"
        L"      --no-prepare / --no-memory / --no-storage / --no-network\n"
        L"                                       Skip that step in the full flow.\n"
        L"  Synchronus.exe --profile performance|balanced\n"
        L"                                       Performance holds the tuned power plan and the timer.\n"
        L"                                       Balanced hands both back to Windows.\n"
        L"  Synchronus.exe --export FILE         Save step choices and preferences to FILE.\n"
        L"  Synchronus.exe --import FILE         Load them from FILE.\n"
        L"  Synchronus.exe --probe               Show what the Network and Audio steps would change,\n"
        L"                                       the hardware, and any game running. Changes nothing.\n"
        L"  Synchronus.exe --yes                 Do not prompt for confirmation.\n"
        L"  Synchronus.exe --no-pause            Do not pause at the end, and skip the\n"
        L"                                       per-tweak dwell (scripting).\n"
        L"  Synchronus.exe --service             Internal: service entry point (SCM only).\n\n"
        L"Log: %s\n",
        kVersion, kCompany, kCompanyUrl, LogFilePath().c_str());
}

struct Options {
    std::wstring command;  // benchmark | install | apply | status | stop | start | uninstall | service | ppm | gpu | default
    ULONG resolution = 0;  // 0 = not specified
    BenchmarkConfig bench;
    bool yes = false;
    bool noPause = false;
    bool elevated = false;
    bool cli = false;
    bool gui = false;
    bool ppm = false;      // force PPM tweaks even on turbo CPUs
    bool noPpm = false;    // skip the PPM step
    bool gpu = false;      // force GPU tweaks
    bool noGpu = false;    // skip the GPU step
    bool afterburner = false;
    bool noAfterburner = false;
    bool noPrepare = false;
    bool noMemory = false;
    bool noStorage = false;
    bool noNetwork = false;
    bool audio = false;        // include the Audio step in the full flow
    std::wstring value;        // --profile name, or the --export / --import file
    int fidelity = 1;          // 0 low, 1 medium (default), 2 high
    bool fidelitySet = false;
    bool samplesSet = false;
    bool passesSet = false;
    bool verifySet = false;
    bool showWindow = false;
    bool measuredHandoff = false;  // --measured: --resolution is a chosen hold, not a user pin
};

bool ParseOptions(const std::vector<std::wstring>& args, Options& opts) {
    bool quick = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        // Parses the next argument as an unsigned number >= minimum.
        auto needValue = [&](ULONG& target, ULONG minimum, const wchar_t* what) {
            if (i + 1 >= args.size()) {
                Err(Format(L"%s requires a value.", what));
                return false;
            }
            wchar_t* end = nullptr;
            const unsigned long v = wcstoul(args[++i].c_str(), &end, 10);
            if (end == args[i].c_str() || *end != L'\0' || v < minimum) {
                Err(Format(L"%s requires a whole number >= %lu.", what, minimum));
                return false;
            }
            target = v;
            return true;
        };
        ULONG v = 0;
        if (a == L"--benchmark" || a == L"--install" || a == L"--apply" ||
            a == L"--status" || a == L"--stop" || a == L"--start" ||
            a == L"--uninstall" || a == L"--service" || a == L"--health" || a == L"--guard") {
            opts.command = a.substr(2);
        } else if (a == L"--self-test") {
            opts.command = L"self-test";
        } else if (a == L"--apply-ppm") {
            opts.command = L"ppm";
        } else if (a == L"--apply-gpu") {
            opts.command = L"gpu";
        } else if (a == L"--apply-afterburner") {
            opts.command = L"afterburner";
        } else if (a == L"--afterburner") {
            opts.afterburner = true;
        } else if (a == L"--no-afterburner") {
            opts.noAfterburner = true;
        } else if (a == L"--apply-prepare") {
            opts.command = L"prepare";
        } else if (a == L"--apply-memory") {
            opts.command = L"memory";
        } else if (a == L"--apply-storage") {
            opts.command = L"storage";
        } else if (a == L"--apply-network") {
            opts.command = L"network";
        } else if (a == L"--apply-audio") {
            opts.command = L"audio";
        } else if (a == L"--restore-network") {
            opts.command = L"restore-network";
        } else if (a == L"--restore-audio") {
            opts.command = L"restore-audio";
        } else if (a == L"--probe") {
            opts.command = L"probe";
        } else if (a == L"--no-network") {
            opts.noNetwork = true;
        } else if (a == L"--audio") {
            opts.audio = true;
        } else if (a == L"--profile" || a == L"--export" || a == L"--import") {
            if (i + 1 >= args.size()) {
                Err(a == L"--profile" ? L"--profile requires performance or balanced." : a + L" requires a file name.");
                return false;
            }
            opts.command = a.substr(2);
            opts.value = args[++i];
            if (a == L"--profile" && opts.value != L"performance" && opts.value != L"balanced") {
                Err(L"--profile requires performance or balanced.");
                return false;
            }
        } else if (a == L"--resolution") {
            if (!needValue(opts.resolution, 1, L"--resolution (100-ns units, e.g. 5070 = 0.507 ms)")) return false;
        } else if (a == L"--measured") {
            opts.measuredHandoff = true;
        } else if (a == L"--from") {
            if (!needValue(opts.bench.from, 1, L"--from (100-ns units)")) return false;
        } else if (a == L"--to") {
            if (!needValue(opts.bench.to, 1, L"--to (100-ns units)")) return false;
        } else if (a == L"--step") {
            if (!needValue(opts.bench.step, 1, L"--step (100-ns units)")) return false;
        } else if (a == L"--fidelity") {
            if (i + 1 >= args.size()) {
                Err(L"--fidelity requires low, medium, or high.");
                return false;
            }
            const std::wstring f = args[++i];
            if (f == L"low") opts.fidelity = 0;
            else if (f == L"med" || f == L"medium") opts.fidelity = 1;
            else if (f == L"high") opts.fidelity = 2;
            else {
                Err(L"--fidelity requires low, medium, or high.");
                return false;
            }
            opts.fidelitySet = true;
        } else if (a == L"--samples") {
            if (!needValue(v, 10, L"--samples")) return false;
            opts.bench.samples = static_cast<int>(v);
            opts.samplesSet = true;
        } else if (a == L"--passes") {
            if (!needValue(v, 1, L"--passes")) return false;
            opts.bench.passes = static_cast<int>(std::min<ULONG>(v, 20));
            opts.passesSet = true;
        } else if (a == L"--verify") {
            if (!needValue(v, 100, L"--verify")) return false;
            opts.bench.verifySamples = static_cast<int>(v);
            opts.verifySet = true;
        } else if (a == L"--margin") {
            if (!needValue(v, 0, L"--margin (100-ns units)")) return false;
            opts.bench.margin = v;
            opts.bench.marginSet = true;
        } else if (a == L"--quick") {
            quick = true;
        } else if (a == L"--cli") {
            opts.cli = true;
        } else if (a == L"--gui") {
            opts.gui = true;
        } else if (a == L"--ppm") {
            opts.ppm = true;
        } else if (a == L"--no-ppm") {
            opts.noPpm = true;
        } else if (a == L"--gpu") {
            opts.gpu = true;
        } else if (a == L"--no-gpu") {
            opts.noGpu = true;
        } else if (a == L"--no-prepare") {
            opts.noPrepare = true;
        } else if (a == L"--no-memory") {
            opts.noMemory = true;
        } else if (a == L"--no-storage") {
            opts.noStorage = true;
        } else if (a == L"--yes" || a == L"-y") {
            opts.yes = true;
        } else if (a == L"--no-pause") {
            opts.noPause = true;
        } else if (a == L"--elevated") {
            opts.elevated = true;
        } else if (a == L"--show") {
            opts.showWindow = true;
        } else if (a == L"--help" || a == L"-h" || a == L"/?") {
            opts.command = L"help";
        } else if (a == L"--version") {
            opts.command = L"version";
        } else {
            Err(Format(L"Unknown argument: %s (try --help)", a.c_str()));
            return false;
        }
    }
    if (quick) {
        // Coarse preview; explicit flags given alongside still win.
        BenchmarkConfig defaults;
        if (opts.bench.step == defaults.step) opts.bench.step = 20;
        if (!opts.passesSet && opts.bench.passes == defaults.passes) {
            opts.bench.passes = 1;
            opts.passesSet = true;
        }
        if (!opts.samplesSet && opts.bench.samples == defaults.samples) {
            opts.bench.samples = 40;
            opts.samplesSet = true;
        }
        if (!opts.verifySet && opts.bench.verifySamples == defaults.verifySamples) {
            opts.bench.verifySamples = 300;
            opts.verifySet = true;
        }
    }
    if (opts.bench.from && opts.bench.to && opts.bench.to <= opts.bench.from) {
        Err(L"--to must be greater than --from.");
        return false;
    }
    if (opts.ppm && opts.noPpm) {
        Err(L"--ppm and --no-ppm cannot be used together.");
        return false;
    }
    if (opts.gpu && opts.noGpu) {
        Err(L"--gpu and --no-gpu cannot be used together.");
        return false;
    }
    if (opts.afterburner && opts.noAfterburner) {
        Err(L"--afterburner and --no-afterburner cannot be used together.");
        return false;
    }
    return true;
}

void RestartInstalledService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE svc = scm ? OpenServiceW(scm, kServiceName, SERVICE_START) : nullptr;
    if (svc) {
        StartServiceW(svc, 0, nullptr);
        CloseServiceHandle(svc);
    }
    if (scm) CloseServiceHandle(scm);
}

// Shared by --benchmark and the install flow. Stops a running service for the
// duration when we are allowed to (its request would mask every candidate
// coarser than it). `stoppedService` tells the caller to restart it.
BenchmarkResult BenchmarkSystem(const Options& opts, bool& stoppedService) {
    stoppedService = false;
    if (ServiceState() == 1) {
        if (IsAdmin()) {
            Out(L"Stopping the running Synchronus service for the duration of the benchmark "
                L"(its request would mask every candidate coarser than it)...");
            stoppedService = StopInstalledService();
        } else {
            Out(L"WARNING: the Synchronus service is running and this console is not elevated, "
                L"so candidates coarser than the service's resolution cannot be measured. Run "
                L"elevated or use --stop first.");
        }
    }

    Out(L"\nBenchmarking Sleep(1) response across timer resolutions. Each candidate is requested "
        L"with NtSetTimerResolution, Sleep(1) is timed with QueryPerformanceCounter, then the "
        L"request is released. A sample 'misses a tick' when it sleeps at least half a tick "
        L"longer than the candidate's typical value (e.g. 1.5 ms instead of 1.0 ms).");
    BenchmarkConfig cfg = opts.bench;
    const gui::MeasurePlan plan = gui::MeasurePlanFor(opts.fidelity);
    if (!opts.samplesSet) cfg.samples = plan.samples;
    if (!opts.passesSet) cfg.passes = plan.passes;
    if (!opts.verifySet) cfg.verifySamples = plan.verifySamples;
    return RunBenchmark(cfg);
}

bool Confirm(const Options& opts, const std::wstring& question, bool defaultYes = true) {
    if (opts.yes) return true;
    DWORD mode = 0;
    const HANDLE stdinHandle = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(stdinHandle, &mode)) return defaultYes;  // redirected: don't block scripts
    wprintf(L"%s %s ", question.c_str(), defaultYes ? L"[Y/n]" : L"[y/N]");
    wchar_t answer[16];
    if (!fgetws(answer, _countof(answer), stdin)) return defaultYes;
    if (answer[0] == L'\0' || answer[0] == L'\n') return defaultYes;
    return answer[0] == L'y' || answer[0] == L'Y';
}

// Console only. The GUI asks on its welcome screen instead. --yes, an explicit
// --fidelity, or an explicit --samples keeps the parsed choice.
Options PromptFidelity(Options opts) {
    if (opts.yes || opts.fidelitySet || opts.samplesSet) return opts;
    DWORD mode = 0;
    const HANDLE stdinHandle = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(stdinHandle, &mode)) return opts;
    const gui::MeasurePlan plans[3] = {gui::MeasurePlanFor(0), gui::MeasurePlanFor(1), gui::MeasurePlanFor(2)};
    Out(L"How thoroughly should each interval be measured?");
    const wchar_t* names[3] = {L"Low", L"Medium", L"High"};
    for (int i = 0; i < 3; ++i) {
        Out(Format(L"  [%d] %-7s %3d back-to-back samples, %d pass%s, verify %d   ~%s%s", i + 1, names[i],
                   plans[i].samples, plans[i].passes, plans[i].passes == 1 ? L"" : L"es", plans[i].verifySamples,
                   FormatDuration(plans[i].seconds).c_str(), i == 1 ? L"   (default)" : L""));
    }
    wprintf(L"Choice [2]: ");
    wchar_t answer[32];
    if (!fgetws(answer, _countof(answer), stdin)) return opts;
    if (answer[0] == L'\0' || answer[0] == L'\n' || answer[0] == L'\r') return opts;
    if (answer[0] == L'1' || _wcsnicmp(answer, L"low", 3) == 0) opts.fidelity = 0;
    else if (answer[0] == L'2' || _wcsnicmp(answer, L"med", 3) == 0) opts.fidelity = 1;
    else if (answer[0] == L'3' || _wcsnicmp(answer, L"high", 4) == 0) opts.fidelity = 2;
    else Out(L"Unrecognised choice; using medium.");
    opts.fidelitySet = true;
    return opts;
}

// Returns 0 applied, 1 failed, 2 skipped.
int OfferPpm(const Options& opts) {
    if (opts.noPpm) {
        Out(L"Skipping PPM tweaks (--no-ppm).");
        return 2;
    }
    const gui::CpuProbeView p = ProbeCpu();
    PrintCpuProbe(p);
    if (p.alreadyApplied) {
        Out(L"PPM tweaks were applied on a previous run; writing them again to harden and verify.");
    }

    const bool locked = p.mode == gui::CpuProbeView::Mode::Locked;
    const bool dynamic = p.mode == gui::CpuProbeView::Mode::Dynamic;
    bool apply = opts.ppm;
    if (!apply) {
        if (opts.yes) {
            apply = locked;
        } else if (locked) {
            apply = Confirm(opts,
                            L"This CPU looks like a locked/static frequency. Apply PPM tweaks "
                            L"(PERFCHECK 5000 ms, disable core parking, idle thresholds 95%) to cut "
                            L"periodic power-management DPCs?");
        } else if (dynamic) {
            apply = Confirm(opts,
                            L"This CPU uses dynamic boost. The 5000 ms PPM interval is meant for "
                            L"locked-multiplier CPUs and can delay turbo. Apply anyway?",
                            false);
        } else {
            apply = Confirm(opts,
                            L"Could not tell whether the multiplier is locked. Apply PPM tweaks anyway "
                            L"(safe to revert with --uninstall)?",
                            false);
        }
    }
    if (!apply) {
        Out(L"PPM tweaks not applied. Re-run with --apply-ppm after locking the multiplier in BIOS, "
            L"or pass --ppm to force them.");
        return 2;
    }
    g_ppmDwell = !opts.noPause;
    Out(L"Applying processor power-management tweaks (from PC-Tuning, for static-frequency CPUs).");
    Out(L"--no-pause skips the per-setting dwells.");
    return ApplyPpmTweaks() ? 0 : 1;
}

int OfferGpu(const Options& opts) {
    if (opts.noGpu) {
        Out(L"Skipping GPU tweaks (--no-gpu).");
        return 2;
    }
    const gui::GpuProbeView g = ProbeGpu();
    PrintGpuProbe(g);
    if (g.alreadyApplied) {
        Out(L"GPU tweaks were applied on a previous run; writing them again to harden and verify.");
    }
    bool apply = opts.gpu || opts.yes;
    if (!apply) {
        apply = Confirm(opts,
                        L"Apply GPU driver optimization (HAGS, overlays off, NVIDIA/AMD control-panel "
                        L"equivalents: max performance, VSync off, low latency, ReBAR, P2 off)?");
    }
    if (!apply) {
        Out(L"GPU tweaks not applied. Re-run with --apply-gpu, or pass --gpu to force them.");
        return 2;
    }
    g_ppmDwell = !opts.noPause;
    Out(L"Applying GPU driver optimization tweaks. Each change is explained before it is written.");
    return ApplyGpuTweaks() ? 0 : 1;
}

int OfferAfterburner(const Options& opts) {
    if (opts.noAfterburner) {
        Out(L"Skipping Afterburner (--no-afterburner).");
        return 2;
    }
    bool apply = opts.afterburner || opts.yes;
    if (!apply) {
        apply = Confirm(opts,
                        L"Download MSI Afterburner if it is missing and scan an NVIDIA overclock? "
                        L"The download and scan take about 30 minutes. The curve is applied now, saved as profile 1, "
                        L"and applied at every logon.");
    }
    if (!apply) {
        Out(L"Afterburner was not installed. Re-run with --apply-afterburner.");
        return 2;
    }
    return ApplyAfterburner() ? 0 : 1;
}

int CmdApplyPpm(const Options& opts) {
    Options forced = opts;
    forced.ppm = true;
    return OfferPpm(forced) == 1 ? 1 : 0;
}

int CmdApplyGpu(const Options& opts) {
    Options forced = opts;
    forced.gpu = true;
    return OfferGpu(forced) == 1 ? 1 : 0;
}

// Returns process exit code.
// If admin is required but missing, re-launches elevated and returns 0 in
// the parent (the elevated copy does the work in its own console).
int RequireAdmin(const Options& opts, const std::vector<std::wstring>& rawArgs, bool& relaunched) {
    relaunched = false;
    if (IsAdmin()) return -1;  // proceed in-process (sentinel: no early exit)
    if (opts.elevated) {
        Err(L"Administrator privileges are required and elevation did not take effect.");
        return 1;
    }
    Out(L"Requesting administrator privileges (approve the UAC prompt)...");
    if (!RelaunchElevated(ElevatedArgs(rawArgs))) {
        Err(L"Elevation was declined or failed. Synchronus must run as administrator.");
        return 1;
    }
    relaunched = true;
    return 0;
}

int CmdStatus() {
    ULONG slowest = 0, fastest = 0, current = 0;
    QueryResolutions(slowest, fastest, current);
    Out(Format(L"Current timer resolution: %.4f ms (kernel range %.4f-%.4f ms)",
               UnitsToMs(current), UnitsToMs(fastest), UnitsToMs(slowest)));

    DWORD globalFlag = 0;
    const bool hasGlobal = RegGetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kGlobalFlagName, globalFlag);
    Out(Format(L"GlobalTimerResolutionRequests: %s",
               hasGlobal ? (globalFlag ? L"1 (system-wide requests)" : L"0 (per-process only)")
                         : L"<not set> (per-process only)"));

    DWORD desired = 0, applied = 0;
    const bool configured = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", desired);
    RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"AppliedResolution", applied);

    switch (ServiceState()) {
        case 0:
            Out(L"Service: not installed. Run Synchronus.exe to benchmark and install it.");
            break;
        case 1:
            Out(Format(L"Service: RUNNING (auto-start, LocalSystem), requesting %.4f ms; kernel reports %.4f ms%s",
                       UnitsToMs(desired), UnitsToMs(applied),
                       applied && desired && applied < desired ? L" (another process asks for finer)"
                       : applied && desired && applied > desired ? L" (request NOT honoured)"
                                                                 : L""));
            break;
        default:
            Out(L"Service: installed but not running (see --start).");
            break;
    }
    if (configured) {
        Out(Format(L"Configured resolution: %lu (%.4f ms) at %s", desired,
                   UnitsToMs(desired), GetInstallPath().c_str()));
    }
    DWORD ppm = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"PpmApplied", ppm) && ppm) {
        Out(Format(L"PPM tweaks: applied (PERFCHECK %u ms, core parking off, idle thresholds 95%%)",
                   CurrentPerfCheckMs()));
    } else {
        const gui::CpuProbeView p = ProbeCpu();
        Out(Format(L"PPM tweaks: not applied (%s)", p.reason.c_str()));
    }
    DWORD gpu = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GpuApplied", gpu) && gpu) {
        Out(L"GPU tweaks: applied (HAGS, overlays, NVIDIA/AMD driver profile)");
    } else {
        const gui::GpuProbeView g = ProbeGpu();
        Out(Format(L"GPU tweaks: not applied (%s)", g.detail.c_str()));
    }
    return 0;
}

int CmdBenchmark(const Options& opts) {
    const Options chosen = PromptFidelity(opts);
    bool stoppedService = false;
    const BenchmarkResult r = BenchmarkSystem(chosen, stoppedService);
    int rc = 0;
    if (r.winner == 0) {
        Err(r.failure.empty() ? L"Benchmark failed." : r.failure);
        if (!r.csvPath.empty()) Out(Format(L"Per-candidate data: %s", r.csvPath.c_str()));
        rc = 1;
    } else {
        PrintBenchmarkSummary(r);
        const ULONG shown = r.hold ? r.hold : r.winner;
        if (stoppedService && r.fromAggregate) {
            Out(Format(L"\nThe service is starting again at %.4f ms, the lowest aggregate score across saved runs.",
                       UnitsToMs(shown)));
        } else {
            Out(Format(L"\nNothing was changed. Run with no arguments (or --install) to hold %.4f ms "
                       L"permanently via the startup service.",
                       UnitsToMs(shown)));
        }
    }
    if (stoppedService) {
        Out(L"Restarting the Synchronus service...");
        RestartInstalledService();
    }
    return rc;
}

// The default flow: benchmark (unless --resolution pins a value), then
// install/update the service at the winner.
int CmdInstall(const Options& opts, bool interactiveDefault) {
    if (!opts.noPrepare) {
        if (opts.yes || Confirm(opts, L"Create a System Restore point before tuning?")) {
            g_ppmDwell = !opts.noPause;
            ApplyPrepareTweaks();
        }
    }
    ULONG desired = opts.resolution;

    if (desired != 0) {
        ULONG slowest = 0, fastest = 0, current = 0;
        QueryResolutions(slowest, fastest, current);
        if (desired < fastest) {
            Out(Format(L"Requested %lu is below the kernel fastest %lu; clamping.",
                       desired, fastest));
            desired = fastest;
        }
        if (slowest != 0 && desired > slowest) {
            Out(Format(L"Requested %lu is above the kernel slowest %lu; clamping.",
                       desired, slowest));
            desired = slowest;
        }
        Out(Format(L"Using requested resolution: %lu (%.4f ms)", desired, UnitsToMs(desired)));
    } else {
        // The install below (re)starts the service, so do not restart it here.
        bool stoppedService = false;
        const BenchmarkResult r = BenchmarkSystem(PromptFidelity(opts), stoppedService);
        if (r.winner == 0) {
            Err(r.failure.empty() ? L"Benchmark failed; nothing was installed."
                                  : r.failure + L" Nothing was installed.");
            if (!r.csvPath.empty()) Out(Format(L"Per-candidate data: %s", r.csvPath.c_str()));
            Out(L"To pin a value anyway: Synchronus.exe --install --resolution <100-ns units>");
            return 2;
        }
        desired = ResolutionToHold(ProgramDataDir(), r.winner, false);
        if (r.winner && desired != r.winner) {
            Out(Format(L"This run selected %.4f ms. More than one run is saved, so the timer is set to "
                       L"%.4f ms, the lowest aggregate score.",
                       UnitsToMs(r.winner), UnitsToMs(desired)));
        }
        PrintBenchmarkSummary(r);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"BenchmarkBoundary", r.boundary);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"BenchmarkMedianMicroMs",
                    static_cast<DWORD>(r.winnerStats.median * 1000.0));
    }

    (void)interactiveDefault;
    const bool userPin = opts.resolution != 0 && !opts.measuredHandoff;
    if (!InstallService(desired, userPin)) {
        Err(L"Install failed; see the log for details.");
        return 1;
    }

    Out(Format(L"\nInstalled. The '%s' service (auto-start, LocalSystem) is now "
               L"holding %.4f ms and will do so at every boot.",
               kServiceName, UnitsToMs(desired)));
    DWORD globalFlag = 0;
    if (RegGetDword(HKEY_LOCAL_MACHINE, kKernelRegKey, kGlobalFlagName, globalFlag) && globalFlag == 1) {
        Out(L"Note: GlobalTimerResolutionRequests is set, so this request applies "
            L"system-wide rather than only per-process once the machine has "
            L"rebooted with the flag present. The service itself is already "
            L"holding the resolution now.");
    }
    Out(L"Check anytime with:  Synchronus.exe --status");
    Out(L"Remove with:          Synchronus.exe --uninstall");
    OfferPpm(opts);
    OfferGpu(opts);
    OfferAfterburner(opts);
    if (!opts.noMemory) {
        if (opts.yes || Confirm(opts, L"Apply memory tweaks (system-managed pagefile, disable memory compression)?")) {
            g_ppmDwell = !opts.noPause;
            ApplyMemoryTweaks();
        }
    }
    if (!opts.noStorage) {
        if (opts.yes || Confirm(opts, L"Apply storage tweaks (PCIe ASPM off, USB suspend off, TRIM, SysMain off)?")) {
            g_ppmDwell = !opts.noPause;
            ApplyStorageTweaks();
        }
    }
    if (!opts.noNetwork) {
        if (opts.yes || Confirm(opts, L"Apply network tweaks (adapter power saving off, interrupt moderation off, "
                                      L"Windows Update sharing off)? They take effect after a restart.")) {
            g_ppmDwell = !opts.noPause;
            ApplyNetworkTweaks();
        }
    }
    // Audio changes how devices sound, so it runs only when it is asked for.
    if (opts.audio || (!opts.yes && Confirm(opts,
                                            L"Turn off audio enhancements on the connected devices? A device that relies "
                                            L"on an effect will sound plainer.",
                                            false))) {
        g_ppmDwell = !opts.noPause;
        ApplyAudioTweaks();
    }
    Out(L"Restart when you are ready. Windows cannot change BIOS, so set these by hand:");
    Out(L"  Lock the CPU multiplier. Disable Intel Turbo / EIST / Speed Shift, or AMD PBO / Precision Boost.");
    Out(L"  Disable deep C-states. Leave C1 if the machine will not POST without it.");
    Out(L"  Enable XMP (Intel) or DOCP (AMD) at the RAM's rated frequency, and DRAM voltage if the profile needs it.");
    Out(L"  SATA/NVMe in AHCI. Enable Above 4G / Resizable BAR if you want ReBAR.");
    return 0;
}

HANDLE g_applyStop = nullptr;
BOOL WINAPI ApplyCtrlHandler(DWORD) {
    if (g_applyStop) SetEvent(g_applyStop);
    return TRUE;
}

int CmdApply(const Options& opts) {
    ULONG slowest = 0, fastest = 0, current = 0;
    if (!QueryResolutions(slowest, fastest, current)) {
        Err(L"NtQueryTimerResolution failed.");
        return 1;
    }
    ULONG desired = opts.resolution != 0 ? opts.resolution : fastest;
    desired = std::max<ULONG>(desired, fastest);
    if (slowest != 0) desired = std::min<ULONG>(desired, slowest);

    DisablePowerThrottling();
    ULONG applied = 0;
    if (NtSetTimerResolution(desired, TRUE, &applied) != 0) {
        Err(L"NtSetTimerResolution failed.");
        return 1;
    }
    Out(Format(L"Holding timer resolution at %.4f ms in this process. Ctrl+C to release.",
               UnitsToMs(applied)));
    if (ServiceState() == 1) {
        Out(L"(The Synchronus service is also running; the lower of the two requests wins.)");
    }
    g_applyStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(ApplyCtrlHandler, TRUE);
    WaitForSingleObject(g_applyStop, INFINITE);
    NtSetTimerResolution(desired, FALSE, &current);
    Out(L"\nResolution released.");
    return 0;
}

int CmdStartStop(bool start) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        Err(L"OpenSCManager failed.");
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, kServiceName,
                                 SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        Err(L"Service is not installed.");
        CloseServiceHandle(scm);
        return 1;
    }
    bool ok = true;
    if (start) {
        ok = StartServiceW(svc, 0, nullptr) != 0 ||
             GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
        ok = ok && WaitForServiceState(svc, SERVICE_RUNNING, 15000);
        Out(ok ? L"Service started." : L"Service failed to start.");
    } else {
        ok = StopInstalledService();
        Out(ok ? L"Service stopped." : L"Service did not stop cleanly.");
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok ? 0 : 1;
}

void EnsureConsole() {
    if (HasConsole(STD_OUTPUT_HANDLE)) {
        g_console = true;
        return;
    }
    // Output that was sent to a file or a pipe stays there. Attaching a console would take it away.
    const HANDLE redirected = GetStdHandle(STD_OUTPUT_HANDLE);
    if (redirected && redirected != INVALID_HANDLE_VALUE) {
        const DWORD type = GetFileType(redirected);
        if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK) return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        g_console = true;
    } else if (AllocConsole()) {
        g_console = true;
        g_allocatedConsole = true;
        SetConsoleTitleW(L"Synchronus  \u00B7  Lucius & Wayne Systems");
    } else {
        return;
    }
    FILE* out = nullptr;
    FILE* err = nullptr;
    FILE* in = nullptr;
    freopen_s(&out, "CONOUT$", "w", stdout);
    freopen_s(&err, "CONOUT$", "w", stderr);
    freopen_s(&in, "CONIN$", "r", stdin);
}

// Read-only. Prints what the newer steps would do on this PC without doing it.
int CmdProbe() {
    Out(Format(L"Synchronus %s probe. Nothing is changed.", kVersion));
    Out(L"");
    Out(L"Hardware: " + gui::HardwareSummary());
    Out(Format(L"Profile: %s chosen, %s active", gui::ProfileName(gui::ChosenProfile()), gui::ProfileName(gui::ActiveProfile())));

    Out(L"");
    Out(L"Network step");
    const gui::NetPlan plan = gui::PlanNetwork(gui::NetOptions{});
    if (plan.adapters.empty()) Out(L"  no physical network adapter found");
    for (const auto& a : plan.adapters) {
        Out(Format(L"  %s%s", a.name.c_str(), a.wifi ? L"  (Wi-Fi)" : L""));
        if (a.changes.empty()) Out(L"    this driver has none of the settings the step changes");
        for (const auto& c : a.changes) {
            Out(Format(L"    %-34s %s  ->  %s%s", c.title.c_str(), c.from.empty() ? L"(default)" : c.from.c_str(), c.to.c_str(),
                       c.already ? L"   already set" : L""));
        }
    }
    if (plan.hasWifi) {
        const unsigned wifiWant = gui::LowPower() ? 3u : 0u;
        Out(plan.wifiPowerReadable ? Format(L"  Wi-Fi power plan level: %u  ->  %u%s", plan.wifiPowerAc, wifiWant,
                                            plan.wifiPowerAc == wifiWant ? L"   already set" : L"")
                                   : L"  Wi-Fi power plan level: unreadable");
    }
    Out(plan.deliveryPolicySet ? Format(L"  Windows Update sharing: download mode %u  ->  0%s", plan.deliveryMode,
                                        plan.deliveryMode == 0 ? L"   already set" : L"")
                               : L"  Windows Update sharing: not set  ->  0");
    Out(Format(L"  %d change(s) pending. Applied before: %s", plan.pending, gui::NetworkApplied() ? L"yes" : L"no"));

    Out(L"");
    Out(L"Audio step");
    const auto devices = gui::ListAudioDevices();
    if (devices.empty()) Out(L"  no active audio device found");
    for (const auto& d : devices) {
        Out(Format(L"  %-9s %-52s enhancements %s", d.capture ? L"recording" : L"playback", d.name.c_str(),
                   !d.readable ? L"unreadable" : (d.enhancementsOff ? L"off" : L"on  ->  off")));
    }
    Out(Format(L"  Applied before: %s", gui::AudioApplied() ? L"yes" : L"no"));

    Out(L"");
    Out(L"Games");
    const gui::GameRules rules = gui::LoadGameRules();
    const auto known = gui::WindowsKnownGames();
    Out(Format(L"  Windows lists %u game(s). You added %u and excluded %u.", static_cast<unsigned>(known.size()),
               static_cast<unsigned>(rules.include.size()), static_cast<unsigned>(rules.exclude.size())));
    std::vector<std::pair<DWORD, int>> verdicts;
    gui::GameHit hit;
    if (gui::FindRunningGame(rules, known, verdicts, hit)) Out(L"  Running now: " + hit.path);
    else Out(L"  No game is running now.");

    Out(L"");
    const auto scripts = gui::ListScripts();
    int approved = 0;
    for (const auto& s : scripts)
        if (s.approved) ++approved;
    Out(Format(L"Scripts: %u found in %s, %d approved", static_cast<unsigned>(scripts.size()), gui::ScriptsDir().c_str(), approved));
    return 0;
}

int RunCli(const Options& opts, const std::vector<std::wstring>& args) {
    if (opts.command == L"help") {
        PrintHelp();
        return 0;
    }
    if (opts.command == L"version") {
        wprintf(L"Synchronus %s\n%s\n%s\n", kVersion, kCompany, kCompanyUrl);
        return 0;
    }
    if (opts.command == L"probe") return CmdProbe();
    if (opts.command == L"status") return CmdStatus();
    if (opts.command == L"guard") return CmdGuard();
    if (opts.command == L"apply") return CmdApply(opts);

    // Remaining commands mutate the system and/or benchmark.
    const bool interactiveDefault = opts.command.empty();
    const bool needsAdmin = interactiveDefault || opts.command == L"install" ||
                            opts.command == L"uninstall" || opts.command == L"start" ||
                            opts.command == L"stop" || opts.command == L"ppm" ||
                            opts.command == L"gpu" || opts.command == L"afterburner" ||
                            opts.command == L"benchmark" ||
                            opts.command == L"prepare" || opts.command == L"memory" ||
                            opts.command == L"storage" || opts.command == L"network" || opts.command == L"audio" ||
                            opts.command == L"restore-network" || opts.command == L"restore-audio" ||
                            opts.command == L"profile" || opts.command == L"import";

    // One tuner at a time: two benchmarks fighting over the resolution
    // would invalidate each other's measurements.
    HANDLE mutex = nullptr;
    if (needsAdmin || opts.command == L"benchmark") {
        mutex = CreateMutexW(nullptr, FALSE, L"Global\\Synchronus.SingleInstance");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            Err(L"Another Synchronus operation is already running.");
            CloseHandle(mutex);
            return 1;
        }
    }

    if (opts.command == L"benchmark") {
        const int rc = CmdBenchmark(opts);
        if (mutex) CloseHandle(mutex);
        return rc;
    }

    int exitCode = 0;
    bool done = false;
    if (needsAdmin) {
        bool relaunched = false;
        const int adminRc = RequireAdmin(opts, args, relaunched);
        if (adminRc != -1) {
            exitCode = adminRc;
            done = true;  // either relaunched (child does the work) or failed
        }
    }

    if (!done) {
        if (interactiveDefault || opts.command == L"install") {
            exitCode = CmdInstall(opts, interactiveDefault);
        } else if (opts.command == L"uninstall") {
            exitCode = UninstallService() ? 0 : 1;
            if (exitCode == 0) Out(L"Uninstalled.");
        } else if (opts.command == L"start") {
            exitCode = CmdStartStop(true);
        } else if (opts.command == L"stop") {
            exitCode = CmdStartStop(false);
        } else if (opts.command == L"ppm") {
            exitCode = CmdApplyPpm(opts);
        } else if (opts.command == L"gpu") {
            exitCode = CmdApplyGpu(opts);
        } else if (opts.command == L"afterburner") {
            exitCode = ApplyAfterburner() ? 0 : 1;
        } else if (opts.command == L"prepare") {
            g_ppmDwell = !opts.noPause;
            exitCode = ApplyPrepareTweaks() ? 0 : 1;
        } else if (opts.command == L"memory") {
            g_ppmDwell = !opts.noPause;
            exitCode = ApplyMemoryTweaks() ? 0 : 1;
        } else if (opts.command == L"storage") {
            g_ppmDwell = !opts.noPause;
            exitCode = ApplyStorageTweaks() ? 0 : 1;
        } else if (opts.command == L"network") {
            g_ppmDwell = !opts.noPause;
            exitCode = ApplyNetworkTweaks() ? 0 : 1;
        } else if (opts.command == L"audio") {
            g_ppmDwell = !opts.noPause;
            exitCode = ApplyAudioTweaks() ? 0 : 1;
        } else if (opts.command == L"restore-network") {
            const gui::StepIo io = MakeStepIo();
            gui::RestoreNetwork(&io);
            Out(L"Network settings are back to what they were. Adapter settings return at the next restart.");
        } else if (opts.command == L"restore-audio") {
            const gui::StepIo io = MakeStepIo();
            gui::RestoreAudio(&io);
            Out(L"Audio enhancements are back to what they were.");
        } else if (opts.command == L"profile") {
            const gui::Profile target = opts.value == L"balanced" ? gui::Profile::Balanced : gui::Profile::Performance;
            std::wstring detail;
            gui::SetChosenProfile(target);
            exitCode = ApplyProfileImpl(target, detail) ? 0 : 1;
            Out(detail);
        } else if (opts.command == L"export") {
            exitCode = gui::WriteTextFile(opts.value, gui::ExportSettings(kVersion)) ? 0 : 1;
            Out(exitCode == 0 ? L"Saved step choices and preferences to " + opts.value : L"Could not write " + opts.value);
        } else if (opts.command == L"import") {
            std::wstring text, summary, err;
            if (!gui::ReadTextFile(opts.value, text)) {
                Err(L"Could not read " + opts.value);
                exitCode = 1;
            } else if (!gui::ImportSettings(text, summary, err)) {
                Err(err);
                exitCode = 1;
            } else {
                Out(summary);
                std::wstring detail;
                if (ApplyProfileImpl(gui::ChosenProfile(), detail)) Out(detail);
            }
        } else if (opts.command == L"health") {
            const auto checks = gui::RunHealth(nullptr);
            const gui::HealthSummary sum = gui::Summarize(checks);
            Out(sum.headline);
            for (const auto& c : checks) {
                Out(Format(L"  [%s] %s | %s | %s", gui::HealthStatusText(c.status), c.category.c_str(), c.name.c_str(),
                           c.observed.c_str()));
            }
            exitCode = 0;
        } else if (opts.command == L"self-test") {
            exitCode = gui::SelfTestHealth();
            if (exitCode == 0) exitCode = SelfTestAggregate();
            if (exitCode == 0) exitCode = gui::SelfTestExtras();
            Out(exitCode == 0 ? L"Self-test passed." : L"Self-test failed.");
        }
    }

    if (mutex) CloseHandle(mutex);

    // Double-clicked runs (no arguments) would otherwise vanish before the
    // result can be read. Only the copy that did the work pauses: the
    // pre-elevation parent exits at once while its elevated child (which
    // IsAdmin() here) pauses in its own console.
    if (interactiveDefault && !opts.noPause && IsAdmin()) {
        wprintf(L"\nPress Enter to close...");
        wchar_t line[8];
        fgetws(line, _countof(line), stdin);
    }

    return exitCode;
}

void DeleteLeftover(const std::wstring& path) {
    for (int i = 0; i < 10; ++i) {
        if (DeleteFileW(path.c_str())) return;
        const DWORD rc = GetLastError();
        if (rc == ERROR_FILE_NOT_FOUND || rc == ERROR_PATH_NOT_FOUND) return;
        if (rc != ERROR_SHARING_VIOLATION && rc != ERROR_ACCESS_DENIED) return;
        Sleep(50);
    }
}

void CleanupUpdateBackups() {
    const std::wstring current = GetExePath() + L".old";
    const std::wstring installed = GetInstallPath() + L".old";
    DeleteLeftover(current);
    if (!EqualPath(current, installed)) DeleteLeftover(installed);
}

bool RelaunchUpdated() {
    const std::wstring exe = GetExePath();
    std::wstring dir = exe;
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);
    // --show is only for this relaunch. Start-minimized stays saved for the next normal start.
    std::wstring cmd = L"\"" + exe + L"\" --show";
    AllowSetForegroundWindow(ASFW_ANY);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// Download the announced exe, swap it over this copy and the installed
// service copy, then restart the service if it was running. 0 means the
// caller should relaunch. stop aborts the download only.
int ApplyAppUpdate(const gui::AppUpdate& offer, const std::function<void(const std::wstring&)>& status,
                   const std::atomic<bool>& stop, std::wstring& err) {
    if (stop.load()) return 1;
    wchar_t tempDir[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, tempDir);
    if (n == 0 || n >= MAX_PATH) {
        err = L"Could not find a temporary folder.";
        return 1;
    }
    const std::wstring dest = std::wstring(tempDir) + L"Synchronus-update.exe";
    DeleteFileW(dest.c_str());
    const bool downloaded = gui::DownloadAppUpdate(
        offer, dest,
        [&](uint64_t got, uint64_t total) {
            if (!status) return;
            if (total == 0) status(L"Downloading " + offer.version + L"\u2026");
            else {
                status(Format(L"Downloading %s\u2026  %.0f%%", offer.version.c_str(),
                              (100.0 * static_cast<double>(got)) / static_cast<double>(total)));
            }
        },
        stop, err);
    if (!downloaded) {
        DeleteFileW(dest.c_str());
        if (!stop.load() && !err.empty()) LogLine(L"Update failed: " + err);
        return 1;
    }
    if (stop.load()) {
        DeleteFileW(dest.c_str());
        return 1;
    }
    if (status) status(L"Replacing this copy\u2026");
    if (!gui::ReportAppDownload(offer.version)) {
        LogLine(L"The download counter could not be updated.");
    }

    const bool serviceWasRunning = ServiceState() == 1;
    const bool haveService = ServiceExists();
    if ((haveService || serviceWasRunning) && !StopInstalledService()) {
        err = L"The Synchronus service did not stop, so its copy could not be replaced.";
        DeleteFileW(dest.c_str());
        LogLine(L"Update failed: " + err);
        return 1;
    }

    const std::wstring current = GetExePath();
    const std::wstring installed = GetInstallPath();
    const bool installedExists = GetFileAttributesW(installed.c_str()) != INVALID_FILE_ATTRIBUTES;
    const bool replaceInstalled = (haveService || installedExists) && !EqualPath(current, installed);
    auto restartIfNeeded = [&] {
        if (!serviceWasRunning) return;
        const wchar_t* name = ServiceExistsNamed(kServiceName) ? kServiceName : kLegacyServiceName;
        if (!StartServiceNamed(name)) LogLine(L"The Synchronus service did not restart.");
    };
    if (replaceInstalled) CreateDirectoryW(GetInstallDir().c_str(), nullptr);
    if (replaceInstalled && !gui::ReplaceExecutable(installed, dest, err)) {
        restartIfNeeded();
        DeleteFileW(dest.c_str());
        LogLine(L"Update failed: " + err);
        return 1;
    }
    std::wstring replaceErr;
    if (!gui::ReplaceExecutable(current, dest, replaceErr)) {
        err = replaceInstalled ? (L"The installed copy was updated, but this copy could not be replaced. " + replaceErr)
                               : replaceErr;
        restartIfNeeded();
        DeleteFileW(dest.c_str());
        LogLine(L"Update failed: " + err);
        return 1;
    }
    DeleteFileW(dest.c_str());
    restartIfNeeded();
    LogLine(L"Updated to " + offer.version + L".");
    return 0;
}

gui::SystemView CurrentSystem(const std::wstring& priority = {}) {
    gui::SystemView s;
    ULONG slowest = 0, fastest = 0, current = 0;
    QueryResolutions(slowest, fastest, current);
    s.fastest = fastest;
    s.slowest = slowest;
    s.current = current;
    s.admin = IsAdmin();
    s.serviceState = ServiceState();
    DWORD desired = 0;
    RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"DesiredResolution", desired);
    s.serviceResolution = desired;
    s.priority = priority;
    return s;
}

bool ReadFileVersion(const std::wstring& path, unsigned out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    DWORD handle = 0;
    const DWORD bytes = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (!bytes) return false;
    std::vector<BYTE> block(bytes);
    if (!GetFileVersionInfoW(path.c_str(), 0, bytes, block.data())) return false;
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(block.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return false;
    out[0] = HIWORD(info->dwFileVersionMS);
    out[1] = LOWORD(info->dwFileVersionMS);
    out[2] = HIWORD(info->dwFileVersionLS);
    out[3] = LOWORD(info->dwFileVersionLS);
    return true;
}

int CmpVer(const unsigned a[4], const unsigned b[4]) {
    for (int i = 0; i < 4; ++i) {
        if (a[i] < b[i]) return -1;
        if (a[i] > b[i]) return 1;
    }
    return 0;
}

bool FileExistsPath(const std::wstring& path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsSynchronusExe(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    for (wchar_t& c : name) c = static_cast<wchar_t>(towlower(c));
    return name.size() >= 4 && name.compare(name.size() - 4, 4, L".exe") == 0 && name.compare(0, 10, L"synchronus") == 0;
}

std::wstring ExeFromCommand(const std::wstring& command) {
    if (command.empty()) return {};
    if (command.front() == L'"') {
        const size_t end = command.find(L'"', 1);
        return end == std::wstring::npos ? std::wstring{} : command.substr(1, end - 1);
    }
    const size_t space = command.find(L' ');
    return space == std::wstring::npos ? command : command.substr(0, space);
}

std::wstring StartupTarget() {
    const std::wstring self = GetExePath();
    const std::wstring installed = GetInstallPath();
    unsigned installedVer[4]{};
    unsigned selfVer[4]{};
    const bool haveInstalled = FileExistsPath(installed) && ReadFileVersion(installed, installedVer);
    const bool haveSelf = ReadFileVersion(self, selfVer);
    if (haveInstalled && (!haveSelf || CmpVer(installedVer, selfVer) >= 0)) return installed;
    return self;
}

std::wstring ServiceImagePath(const wchar_t* name) {
    const SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return {};
    const SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_QUERY_CONFIG);
    if (!svc) {
        CloseServiceHandle(scm);
        return {};
    }
    DWORD bytes = 0;
    QueryServiceConfigW(svc, nullptr, 0, &bytes);
    std::vector<BYTE> buf(bytes ? bytes : 1);
    std::wstring image;
    if (bytes && QueryServiceConfigW(svc, reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data()), bytes, &bytes)) {
        const wchar_t* binary = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data())->lpBinaryPathName;
        if (binary) image = ExeFromCommand(binary);
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return image;
}

bool ReadRunValue(HKEY root, REGSAM view, const wchar_t* name, std::wstring& value) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_QUERY_VALUE | view, &key) !=
        ERROR_SUCCESS)
        return false;
    DWORD size = 0;
    DWORD type = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || size < sizeof(wchar_t)) {
        RegCloseKey(key);
        return false;
    }
    std::wstring buf(size / sizeof(wchar_t), L'\0');
    const LONG rc = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) return false;
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    value = std::move(buf);
    return !value.empty();
}

bool WriteRunValue(HKEY root, REGSAM view, const wchar_t* name, const std::wstring& exe) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_SET_VALUE | view, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    const std::wstring quoted = L"\"" + exe + L"\"";
    const LONG rc = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(quoted.c_str()),
                                   static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

void ConsiderNewer(const std::wstring& path, const unsigned selfVer[4], std::wstring& best) {
    if (!IsSynchronusExe(path) || EqualPath(path, GetExePath()) || !FileExistsPath(path)) return;
    unsigned ver[4]{};
    if (!ReadFileVersion(path, ver) || CmpVer(ver, selfVer) <= 0) return;
    if (best.empty()) {
        best = path;
        return;
    }
    unsigned have[4]{};
    if (!ReadFileVersion(best, have) || CmpVer(ver, have) > 0) best = path;
}

struct LiveCopy {
    DWORD pid = 0;
    std::wstring path;
    unsigned ver[4]{};
    bool hasVer = false;
};

bool SynchronusProcessName(const wchar_t* file) {
    std::wstring name = file ? file : L"";
    for (wchar_t& c : name) c = static_cast<wchar_t>(towlower(c));
    return name.size() >= 4 && name.compare(name.size() - 4, 4, L".exe") == 0 && name.compare(0, 10, L"synchronus") == 0;
}

std::vector<LiveCopy> LiveCopies() {
    std::vector<LiveCopy> out;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    const DWORD self = GetCurrentProcessId();
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == self || !SynchronusProcessName(pe.szExeFile)) continue;
            DWORD session = 0;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &session) || session == 0) continue;
            const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!process) continue;
            wchar_t path[MAX_PATH * 2]{};
            DWORD n = _countof(path);
            const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &n);
            CloseHandle(process);
            if (!ok || !IsSynchronusExe(path)) continue;
            LiveCopy copy;
            copy.pid = pe.th32ProcessID;
            copy.path = path;
            copy.hasVer = ReadFileVersion(copy.path, copy.ver);
            out.push_back(std::move(copy));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

bool PidAlive(DWORD pid) {
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return false;
    const DWORD wait = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return wait == WAIT_TIMEOUT;
}

void StopPid(DWORD pid) {
    const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (!process) return;
    TerminateProcess(process, 0);
    WaitForSingleObject(process, 5000);
    CloseHandle(process);
}

void AskRunningToShow() {
    const UINT msg = RegisterWindowMessageW(L"Synchronus.Show");
    if (msg) PostMessageW(HWND_BROADCAST, msg, 0, 0);
}

void AskRunningToExit() {
    const UINT msg = RegisterWindowMessageW(L"Synchronus.Replace");
    if (msg) PostMessageW(HWND_BROADCAST, msg, 0, 0);
}

bool StartDetached(const std::wstring& exe, const std::vector<std::wstring>& args) {
    std::wstring cmd = L"\"" + exe + L"\"";
    for (const auto& arg : args) {
        cmd += L" \"";
        for (wchar_t c : arg) {
            if (c == L'"') cmd += L'\\';
            cmd += c;
        }
        cmd += L"\"";
    }
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    std::wstring dir = exe;
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.empty() ? nullptr : dir.c_str(),
                        &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool PathRunning(const std::wstring& path) {
    for (const auto& copy : LiveCopies())
        if (EqualPath(copy.path, path)) return true;
    return false;
}

void RetargetRun(HKEY root, REGSAM view, const std::wstring& preferred, const unsigned selfVer[4]) {
    std::wstring value;
    if (!ReadRunValue(root, view, L"Synchronus", value)) return;
    const std::wstring exe = ExeFromCommand(value);
    if (!IsSynchronusExe(exe) || EqualPath(exe, preferred)) return;
    unsigned ver[4]{};
    if (ReadFileVersion(exe, ver) && CmpVer(ver, selfVer) > 0) return;
    if (WriteRunValue(root, view, L"Synchronus", preferred))
        LogLine(L"Startup now launches " + preferred + L".");
}

void RetargetShortcut(const std::wstring& lnk, const std::wstring& preferred, const unsigned selfVer[4]) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return;
    IPersistFile* store = nullptr;
    if (FAILED(link->QueryInterface(IID_PPV_ARGS(&store)))) {
        link->Release();
        return;
    }
    if (SUCCEEDED(store->Load(lnk.c_str(), STGM_READWRITE))) {
        wchar_t target[MAX_PATH]{};
        if (SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) && IsSynchronusExe(target) &&
            !EqualPath(target, preferred)) {
            unsigned ver[4]{};
            if (!ReadFileVersion(target, ver) || CmpVer(ver, selfVer) <= 0) {
                link->SetPath(preferred.c_str());
                const size_t slash = preferred.find_last_of(L"\\/");
                if (slash != std::wstring::npos) link->SetWorkingDirectory(preferred.substr(0, slash).c_str());
                if (SUCCEEDED(store->Save(lnk.c_str(), TRUE))) LogLine(L"A startup shortcut now launches " + preferred + L".");
            }
        }
    }
    store->Release();
    link->Release();
}

void RetargetStartupShortcuts(const std::wstring& preferred, const unsigned selfVer[4]) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const int folders[] = {CSIDL_STARTUP, CSIDL_COMMON_STARTUP};
    for (int folderId : folders) {
        wchar_t folder[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr, folderId, nullptr, SHGFP_TYPE_CURRENT, folder))) continue;
        WIN32_FIND_DATAW fd{};
        const HANDLE find = FindFirstFileW((std::wstring(folder) + L"\\*.lnk").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            RetargetShortcut(std::wstring(folder) + L"\\" + fd.cFileName, preferred, selfVer);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (com == S_OK || com == S_FALSE) CoUninitialize();
}

bool RetargetService(const std::wstring& preferred) {
    if (!ServiceExistsNamed(kServiceName) || preferred.empty()) return false;
    const std::wstring image = ServiceImagePath(kServiceName);
    if (image.empty() || EqualPath(image, preferred)) return false;
    if (IsSynchronusExe(image) && FileExistsPath(image)) {
        unsigned imageVer[4]{};
        unsigned preferredVer[4]{};
        if (ReadFileVersion(image, imageVer) && ReadFileVersion(preferred, preferredVer) &&
            CmpVer(imageVer, preferredVer) > 0)
            return false;
    } else if (!image.empty() && !IsSynchronusExe(image) && FileExistsPath(image)) {
        return false;
    }
    const bool wasRunning = ServiceState() == 1;
    if (wasRunning) StopInstalledService();
    const SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    const SC_HANDLE svc = scm ? OpenServiceW(scm, kServiceName, SERVICE_CHANGE_CONFIG) : nullptr;
    const std::wstring binary = L"\"" + preferred + L"\" --service";
    const bool changed = svc && ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
                                                     binary.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (svc) CloseServiceHandle(svc);
    if (scm) CloseServiceHandle(scm);
    if (wasRunning) StartServiceNamed(kServiceName);
    if (changed) LogLine(L"The startup service now runs " + preferred + L".");
    return changed;
}

// The newest copy replaces whatever Synchronus is already set to start, then
// leaves one installed executable for later versions to replace the same way.
bool ClaimNewestInstall(const std::vector<std::wstring>& args) {
    const std::wstring self = GetExePath();
    unsigned selfVer[4]{};
    if (!ReadFileVersion(self, selfVer)) return true;
    const std::wstring canonical = GetInstallPath();

    bool sameRunning = false;
    for (int i = 0; i < 15; ++i) {
        sameRunning = false;
        for (const auto& copy : LiveCopies())
            if (copy.hasVer && CmpVer(copy.ver, selfVer) == 0) sameRunning = true;
        if (!sameRunning) break;
        Sleep(100);
    }

    std::wstring newer;
    ConsiderNewer(canonical, selfVer, newer);
    ConsiderNewer(ServiceImagePath(kServiceName), selfVer, newer);
    std::wstring runValue;
    if (ReadRunValue(HKEY_CURRENT_USER, 0, L"Synchronus", runValue)) ConsiderNewer(ExeFromCommand(runValue), selfVer, newer);
    if (ReadRunValue(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, L"Synchronus", runValue))
        ConsiderNewer(ExeFromCommand(runValue), selfVer, newer);
    for (const auto& copy : LiveCopies())
        if (copy.hasVer && CmpVer(copy.ver, selfVer) > 0) ConsiderNewer(copy.path, selfVer, newer);
    if (!newer.empty()) {
        LogLine(L"A newer Synchronus is installed. Opening that copy.");
        if (!PathRunning(newer)) StartDetached(newer, args);
        else AskRunningToShow();
        return false;
    }

    std::vector<DWORD> older;
    if (!sameRunning) {
        for (const auto& copy : LiveCopies())
            if (!copy.hasVer || CmpVer(copy.ver, selfVer) < 0) older.push_back(copy.pid);
    }
    if (!older.empty()) {
        AskRunningToExit();
        for (int i = 0; i < 20; ++i) {
            bool any = false;
            for (DWORD pid : older)
                if (PidAlive(pid)) any = true;
            if (!any) break;
            Sleep(100);
        }
        for (DWORD pid : older)
            if (PidAlive(pid)) StopPid(pid);
        bool stuck = false;
        for (DWORD pid : older)
            if (PidAlive(pid)) stuck = true;
        if (stuck) {
            LogLine(L"An older Synchronus is still running. This copy left it in place.");
            AskRunningToShow();
            return false;
        }
        LogLine(L"Closed the older Synchronus so this version can take over.");
    }

    std::wstring preferred = self;
    unsigned canonicalVer[4]{};
    const bool haveCanonical = FileExistsPath(canonical) && ReadFileVersion(canonical, canonicalVer);
    const bool replaceCanonical =
        !sameRunning && !EqualPath(self, canonical) && (!haveCanonical || CmpVer(canonicalVer, selfVer) <= 0);
    bool stoppedService = false;
    const bool serviceWasRunning = ServiceState() == 1;
    if (replaceCanonical) {
        const std::wstring image = ServiceImagePath(kServiceName);
        if (serviceWasRunning && (image.empty() || EqualPath(image, canonical))) {
            StopInstalledService();
            stoppedService = true;
        }
        CreateDirectoryW(GetInstallDir().c_str(), nullptr);
        std::wstring err;
        if (gui::ReplaceExecutable(canonical, self, err)) {
            preferred = canonical;
            LogLine(L"Installed this Synchronus over the previous copy.");
        } else {
            LogLine(L"Could not replace the installed copy. Startup will keep using this file. " + err);
            if (stoppedService) StartServiceNamed(kServiceName);
            stoppedService = false;
        }
    } else if (haveCanonical && CmpVer(canonicalVer, selfVer) >= 0) {
        preferred = canonical;
    }

    if (!sameRunning && ServiceExistsNamed(kServiceName) && !EqualPath(ServiceImagePath(kServiceName), preferred))
        RetargetService(preferred);
    if (!sameRunning && serviceWasRunning && ServiceState() != 1) StartServiceNamed(kServiceName);
    (void)stoppedService;

    const auto prefs = gui::LoadMonitorPrefs();
    if (prefs.launchAtLogin && prefs.startupAsked) WriteRunValue(HKEY_CURRENT_USER, 0, L"Synchronus", preferred);
    RetargetRun(HKEY_CURRENT_USER, 0, preferred, selfVer);
    RetargetRun(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, preferred, selfVer);
    RetargetRun(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, preferred, selfVer);
    RetargetStartupShortcuts(preferred, selfVer);
    if (RunHiddenWait(L"C:\\Windows\\System32\\schtasks.exe", L"/Query /TN \"Synchronus Guard\"", 15000) == 0)
        EnsureGuardTask();

    if (!sameRunning) {
        for (const auto& copy : LiveCopies())
            if (copy.hasVer && CmpVer(copy.ver, selfVer) == 0) sameRunning = true;
    }
    if (sameRunning) {
        AskRunningToShow();
        return false;
    }
    if (!EqualPath(self, preferred) && FileExistsPath(preferred)) {
        LogLine(L"Opening the installed Synchronus.");
        if (!StartDetached(preferred, args)) {
            LogLine(L"The installed copy did not open. This copy will stay open.");
            return true;
        }
        return false;
    }
    return true;
}

int RunGui(const Options& opts, const std::vector<std::wstring>& args) {
    CleanupUpdateBackups();
    if (!ClaimNewestInstall(args)) return 0;
    HANDLE mutex = nullptr;
    DWORD mutexError = 0;
    for (int attempt = 0; attempt < 25; ++attempt) {
        mutex = CreateMutexW(nullptr, FALSE, L"Global\\Synchronus.SingleInstance");
        mutexError = GetLastError();
        if (!mutex || mutexError != ERROR_ALREADY_EXISTS) break;
        bool alive = false;
        if (!LiveCopies().empty()) alive = true;
        if (alive || attempt == 24) break;
        CloseHandle(mutex);
        mutex = nullptr;
        Sleep(100);
    }
    if (mutex && mutexError == ERROR_ALREADY_EXISTS) {
        AskRunningToShow();
        CloseHandle(mutex);
        return 0;
    }

    gui::Host host;
    host.version = kVersion;
    host.logPath = LogFilePath();
    host.dataDir = ProgramDataDir();
    host.autoInstall = opts.yes;
    host.showWindow = opts.showWindow;
    host.ppmForce = opts.ppm;
    host.ppmSkip = opts.noPpm;
    host.gpuForce = opts.gpu;
    host.gpuSkip = opts.noGpu;
    host.afterburnerSkip = opts.noAfterburner;
    host.prepareSkip = opts.noPrepare;
    host.memorySkip = opts.noMemory;
    host.storageSkip = opts.noStorage;
    host.pinnedResolution = opts.resolution;
    host.measuredHandoff = opts.measuredHandoff;
    host.fidelity = opts.fidelity;
    host.system = [] { return CurrentSystem(); };
    host.benchmark = [&opts](gui::Feed& feed, int fidelity) -> gui::ResultView {
        g_feed = &feed;
        bool stopped = false;
        Options chosen = opts;
        chosen.fidelity = fidelity;
        chosen.fidelitySet = true;
        const BenchmarkResult r = BenchmarkSystem(chosen, stopped);
        gui::ResultView v;
        v.winner = r.winner;
        v.hold = r.hold ? r.hold : r.winner;
        v.optimum = r.optimum;
        v.boundary = r.boundary;
        v.margin = r.margin;
        v.loop = ViewOf(r.winnerStats);
        v.idle = ViewOf(r.winnerIdleStats);
        v.score = r.winnerScore;
        v.failure = r.failure;
        v.csvPath = r.csvPath;
        v.stoppedService = stopped;
        g_feed = nullptr;
        return v;
    };
    host.install = [](unsigned units, bool userPin, gui::Feed& feed) -> int {
        g_feed = &feed;
        const unsigned hold = ResolutionToHold(ProgramDataDir(), units, userPin);
        if (!IsAdmin()) {
            feed.Log(L"Requesting administrator privileges (approve the UAC prompt)...");
            std::vector<std::wstring> elevated = {
                Format(L"--resolution"), Format(L"%lu", static_cast<unsigned long>(hold)), L"--yes"};
            if (!userPin) elevated.push_back(L"--measured");
            const bool ok = RelaunchElevated(ElevatedArgs(elevated));
            g_feed = nullptr;
            if (!ok) {
                feed.Log(L"ERROR: elevation was declined or failed.");
                return 1;
            }
            return 2;
        }
        const bool ok = InstallService(hold, userPin);
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.probeCpu = [] { return ProbeCpu(); };
    host.probeGpu = [] { return ProbeGpu(); };
    host.applyPpm = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"PPM", L"applying processor power-management tweaks");
        const bool ok = ApplyPpmTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyGpu = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"GPU CONFIG", L"applying GPU driver / Windows graphics tweaks");
        const bool ok = ApplyGpuTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyAfterburner = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"AFTERBURNER", L"installing Afterburner and RivaTuner");
        const bool ok = ApplyAfterburner();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyPrepare = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"PREPARE", L"creating a System Restore point");
        const bool ok = ApplyPrepareTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyMemory = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"MEMORY", L"pagefile and memory compression");
        const bool ok = ApplyMemoryTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyStorage = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"STORAGE", L"SSD, PCIe, USB, TRIM, SysMain");
        const bool ok = ApplyStorageTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyNetwork = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"NETWORK", L"adapter power saving, packet delivery, update sharing");
        const bool ok = ApplyNetworkTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.applyAudio = [](gui::Feed& feed) -> int {
        g_feed = &feed;
        g_ppmDwell = true;
        feed.Phase(L"AUDIO", L"enhancements off on the connected devices");
        const bool ok = ApplyAudioTweaks();
        g_feed = nullptr;
        return ok ? 0 : 1;
    };
    host.restoreNetwork = [] {
        const gui::StepIo io = MakeStepIo();
        gui::RestoreNetwork(&io);
    };
    host.restoreAudio = [] {
        const gui::StepIo io = MakeStepIo();
        gui::RestoreAudio(&io);
    };
    host.networkSkip = opts.noNetwork;
    host.audioForce = opts.audio;
    host.restartService = [] { RestartInstalledService(); };
    host.harden = [](const std::wstring& kind) { HardenRepeatedDriftImpl(kind); };
    host.tidyServices = [] { RemoveUnusedServicesImpl(); };
    if (!opts.yes) {
        host.checkUpdate = [](gui::AppUpdate& offer, const std::atomic<bool>& stop, std::wstring& err) {
            const bool newer = gui::CheckAppUpdate(kVersion, offer, stop, err);
            if (stop.load()) return false;
            if (!err.empty()) LogLine(L"Update check: " + err);
            else if (newer) LogLine(L"Update available: " + offer.version);
            return newer;
        };
        host.applyUpdate = [](const gui::AppUpdate& offer, const std::function<void(const std::wstring&)>& status,
                              const std::atomic<bool>& stop, std::wstring& err) {
            return ApplyAppUpdate(offer, status, stop, err);
        };
    }

    const int rc = gui::Run(host);
    if (mutex) {
        CloseHandle(mutex);
        mutex = nullptr;
    }
    if (rc == 2) {
        if (!RelaunchUpdated()) {
            MessageBoxW(nullptr, L"The new version is in place, but Synchronus could not reopen it.", L"Synchronus",
                        MB_ICONWARNING | MB_OK);
            return 1;
        }
        return 0;
    }
    return rc;
}

void FillTuneChecks(std::vector<gui::HealthCheck>& out, const std::atomic<bool>* cancelled) {
    auto stopped = [&] { return cancelled && cancelled->load(); };
    auto stamp = [] {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        return u.QuadPart;
    };
    auto add = [&](const wchar_t* id, const wchar_t* category, const wchar_t* name, const wchar_t* repair,
                   const wchar_t* choice, bool readable, bool match, const std::wstring& expected,
                   const std::wstring& observed, bool missingClass) {
        if (stopped()) return;
        gui::HealthCheck c;
        c.id = id;
        c.category = category;
        c.name = name;
        c.repair = repair ? repair : L"";
        c.expected = expected;
        c.observed = observed;
        c.checkedAt = stamp();
        if (gui::CheckDisabled(c.id)) {
            c.status = gui::HealthStatus::Disabled;
            c.explanation = L"This check is turned off in Settings.";
            c.repair.clear();
        } else if (missingClass) {
            c.status = gui::HealthStatus::Unsupported;
            c.explanation = L"This processor or device does not expose this setting.";
            c.repair.clear();
        } else if (!readable) {
            c.status = gui::HealthStatus::Inaccessible;
            c.severity = 1;
            c.explanation = L"The live value could not be read. That is not a pass.";
        } else if (match) {
            c.status = gui::HealthStatus::Pass;
            c.explanation = L"Live. This tweak is currently applied.";
            c.repair.clear();
        } else if (!gui::StepChosen(choice)) {
            c.status = gui::HealthStatus::Info;
            c.explanation = L"You left this step off. It is not currently applied.";
            c.repair.clear();
        } else {
            c.status = gui::HealthStatus::Attention;
            c.severity = 1;
            c.explanation = L"Not live. Repair puts the Synchronus value back.";
        }
        out.push_back(std::move(c));
    };

    GUID* scheme = nullptr;
    const bool haveScheme = PowerGetActiveScheme(nullptr, &scheme) == ERROR_SUCCESS && scheme;
    for (const auto& t : kPpmTweaks) {
        DWORD value = 0;
        const bool readable = haveScheme && ReadPowerIndex(scheme, t.subgroup, t.setting, true, value);
        const DWORD want = PpmTarget(t);
        const bool classOnly = t.alias[wcslen(t.alias) - 1] == L'1';
        add((std::wstring(L"power.") + t.alias).c_str(), L"Power and Performance", t.title, L"ppm", L"cpu", readable,
            readable && value == want, Format(L"%lu", want),
            readable ? Format(L"%lu", value) : L"unreadable", classOnly && !readable);
    }
    for (const auto& t : kStorageTweaks) {
        DWORD value = 0;
        const bool readable = haveScheme && ReadPowerIndex(scheme, t.subgroup, t.setting, true, value);
        const DWORD want = PpmTarget(t);
        add((std::wstring(L"storage.") + t.alias).c_str(), L"Storage", t.title, L"storage", L"storage", readable,
            readable && value == want, Format(L"%lu", want),
            readable ? Format(L"%lu", value) : L"unreadable", false);
    }
    if (scheme) LocalFree(scheme);
    if (stopped()) return;

    const gui::GpuProbeView gpu = ProbeGpu();
    NvDrs nv;
    const bool nvOk = gpu.nvidia && nv.Open();
    for (const auto& t : kGpuTweaks) {
        if (!TweakApplies(t, gpu)) continue;
        if (stopped()) break;
        const std::wstring id = std::wstring(L"gpu.") + t.alias;
        const DWORD want = GpuTarget(t);
        if (!GpuSettingKept(t.alias)) {
            add(id.c_str(), L"Windows Configuration", t.title, L"gpu", L"gpu", true, false, Format(L"%lu", want),
                L"the driver does not keep this value", true);
            continue;
        }
        if (t.kind == GpuTweak::Kind::RegDword) {
            if (t.perAdapter) {
                const auto keys = DisplayAdapterKeys(t.vendor);
                if (keys.empty()) {
                    add(id.c_str(), L"Windows Configuration", t.title, L"gpu", L"gpu", false, false,
                        Format(L"%lu", want), L"no matching adapter", true);
                    continue;
                }
                int matched = 0;
                int readable = 0;
                for (const auto& key : keys) {
                    DWORD value = 0;
                    DWORD size = sizeof(value);
                    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), t.regName, RRF_RT_REG_DWORD, nullptr, &value,
                                     &size) == ERROR_SUCCESS) {
                        ++readable;
                        if (value == want) ++matched;
                    }
                }
                add(id.c_str(), L"Windows Configuration", t.title, L"gpu", L"gpu", readable > 0, readable > 0 && matched == readable,
                    Format(L"%lu on every adapter that stores it", want),
                    readable ? Format(L"%d of %d stored values match", matched, readable) : L"not stored on an adapter",
                    readable == 0);
            } else {
                const bool userHive = t.regKey && (wcsstr(t.regKey, L"GameBar") || wcsstr(t.regKey, L"CurrentVersion\\GameDVR"));
                DWORD value = 0;
                DWORD size = sizeof(value);
                const HKEY root = userHive ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
                const bool readable = RegGetValueW(root, t.regKey, t.regName, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
                add(id.c_str(), L"Windows Configuration", t.title, L"gpu", L"gpu", readable, readable && value == want,
                    Format(L"%lu", want), readable ? Format(L"%lu", value) : L"not set", false);
            }
        } else if (t.kind == GpuTweak::Kind::Service) {
            DWORD start = 0;
            const SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            SC_HANDLE svc = scm ? OpenServiceW(scm, t.serviceName, SERVICE_QUERY_CONFIG) : nullptr;
            bool present = svc != nullptr;
            bool disabled = false;
            if (svc) {
                DWORD bytes = 0;
                QueryServiceConfigW(svc, nullptr, 0, &bytes);
                std::vector<unsigned char> buf(bytes ? bytes : 1);
                auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
                if (bytes && QueryServiceConfigW(svc, cfg, bytes, &bytes)) {
                    start = cfg->dwStartType;
                    disabled = start == SERVICE_DISABLED;
                }
                CloseServiceHandle(svc);
            }
            if (scm) CloseServiceHandle(scm);
            add(id.c_str(), L"Windows Configuration", t.title, L"gpu", L"gpu", true, !present || disabled,
                L"disabled or not installed",
                !present ? L"not installed" : Format(L"start type %lu", start), false);
        } else if (t.kind == GpuTweak::Kind::NvDrs) {
            DWORD value = 0;
            const bool readable = nvOk && nv.Get(t.nvId, value);
            add(id.c_str(), L"Windows Configuration", t.title, L"gpu", L"gpu", readable, readable && value == want,
                Format(L"%lu", want), readable ? Format(L"%lu", value) : L"NVIDIA profile could not be read", false);
        }
    }
    nv.Close(false);
}

void PinServiceOff(const wchar_t* name) {
    if (!name || !name[0]) return;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_CHANGE_CONFIG | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return;
    }
    SERVICE_STATUS status{};
    ControlService(svc, SERVICE_CONTROL_STOP, &status);
    ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr,
                         nullptr, nullptr, nullptr);
    SC_ACTION none{SC_ACTION_NONE, 0};
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.cActions = 1;
    failure.lpsaActions = &none;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
}

void WriteTweaksEveryScheme(const PpmTweak* tweaks, size_t count) {
    for (ULONG index = 0; index < 64; ++index) {
        ULONG size = sizeof(GUID);
        GUID scheme{};
        if (PowerEnumerate(nullptr, nullptr, nullptr, ACCESS_SCHEME, index, reinterpret_cast<UCHAR*>(&scheme), &size) !=
            ERROR_SUCCESS)
            break;
        for (size_t i = 0; i < count; ++i) {
            const DWORD want = PpmTarget(tweaks[i]);
            WritePowerIndex(&scheme, tweaks[i].subgroup, tweaks[i].setting, true, want);
            WritePowerIndex(&scheme, tweaks[i].subgroup, tweaks[i].setting, false, want);
        }
    }
}

void MarkGuard(const wchar_t* name) { RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, name, 1); }

void EnsureGuardTask() {
    const std::wstring path = StartupTarget();
    if (path.empty()) return;
    const std::wstring tr = L"\\\"" + path + L"\\\" --guard";
    const std::wstring args = L"/Create /F /SC ONSTART /RU SYSTEM /RL HIGHEST /TN \"Synchronus Guard\" /TR \"" + tr + L"\"";
    const DWORD code = RunHiddenWait(L"C:\\Windows\\System32\\schtasks.exe", args, 20000);
    if (code != 0) LogLine(L"Could not create the Synchronus Guard startup task.");
    else LogLine(L"Synchronus Guard will re-apply hardened settings at startup.");
}

void HardenTimerPersistent() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE svc = scm ? OpenServiceW(scm, kServiceName, SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_QUERY_STATUS) : nullptr;
    if (svc) {
        ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr,
                             nullptr, nullptr, nullptr, nullptr);
        SC_ACTION actions[] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 60000}};
        SERVICE_FAILURE_ACTIONSW failure{};
        failure.dwResetPeriod = 86400;
        failure.cActions = 3;
        failure.lpsaActions = actions;
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);
        SERVICE_FAILURE_ACTIONS_FLAG flag{};
        flag.fFailureActionsOnNonCrashFailures = TRUE;
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag);
        if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
            LogLine(L"The timer service is set to start automatically, but it did not start this time.");
        }
        CloseServiceHandle(svc);
    }
    if (scm) CloseServiceHandle(scm);
    MarkGuard(L"GuardTimer");
    EnsureGuardTask();
    LogLine(L"Timer service hardened: automatic start, restart if it stops, and a startup guard.");
}

void HardenPowerPersistent(bool storage) {
    g_ppmDwell = false;
    // Balanced has handed the power plans back, so nothing is written into them here.
    const bool plans = gui::ActiveProfile() != gui::Profile::Balanced;
    if (!storage) {
        if (plans) WriteTweaksEveryScheme(kPpmTweaks, _countof(kPpmTweaks));
    } else {
        if (plans) WriteTweaksEveryScheme(kStorageTweaks, _countof(kStorageTweaks));
        PinServiceOff(L"SysMain");
    }
    MarkGuard(storage ? L"GuardStorage" : L"GuardPpm");
    EnsureGuardTask();
    LogLine(storage ? L"Storage settings hardened on every power plan. SysMain stays disabled."
                   : L"CPU power settings hardened on every power plan so a plan change cannot restore the defaults.");
}

void HardenGpuPersistent() {
    for (const auto& t : kGpuTweaks) {
        if (t.kind == GpuTweak::Kind::Service) PinServiceOff(t.serviceName);
    }
    RegSetDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\GameDVR", L"AllowGameDVR", 0);
    MarkGuard(L"GuardGpu");
    EnsureGuardTask();
    LogLine(L"Graphics services that should stay off are pinned disabled, and Game DVR policy is locked off.");
}

void HardenMemoryPersistent() {
    g_ppmDwell = false;
    if (gui::LowPower()) {
        RunPowerShell(L"Enable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0", 20000);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemCompDisabled", 0);
        LogLine(L"Memory compression is set to stay on, including from the startup guard.");
    } else {
        RunPowerShell(L"Disable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0", 20000);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemCompDisabled", 1);
        LogLine(L"Memory compression is set to stay off, including from the startup guard.");
    }
    MarkGuard(L"GuardMemory");
    EnsureGuardTask();
}

void HardenRepeatedDriftImpl(const std::wstring& kind) {
    if (kind == L"timer") HardenTimerPersistent();
    else if (kind == L"ppm") HardenPowerPersistent(false);
    else if (kind == L"storage") HardenPowerPersistent(true);
    else if (kind == L"gpu") HardenGpuPersistent();
    else if (kind == L"memory") HardenMemoryPersistent();
}

bool GuardFlag(const wchar_t* name) {
    DWORD value = 0;
    return RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, name, value) && value != 0;
}

void RemoveUnusedServicesImpl() {
    if (ServiceExistsNamed(kLegacyServiceName)) {
        LogLine(L"Removing the unused TimerResolution service left by an older build.");
        StopServiceNamed(kLegacyServiceName);
        DeleteServiceNamed(kLegacyServiceName);
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_CONFIG);
    if (svc) {
        DWORD bytes = 0;
        QueryServiceConfigW(svc, nullptr, 0, &bytes);
        std::vector<unsigned char> buf(bytes ? bytes : 1);
        if (bytes && QueryServiceConfigW(svc, reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data()), bytes, &bytes)) {
            std::wstring image = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data())->lpBinaryPathName
                                     ? reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data())->lpBinaryPathName
                                     : L"";
            if (image.size() >= 2 && image.front() == L'"') {
                const size_t end = image.find(L'"', 1);
                image = image.substr(1, end == std::wstring::npos ? std::wstring::npos : end - 1);
            } else {
                const size_t space = image.find(L' ');
                if (space != std::wstring::npos) image.resize(space);
            }
            if (!image.empty() && GetFileAttributesW(image.c_str()) == INVALID_FILE_ATTRIBUTES) {
                LogLine(L"Removing the Synchronus service because its program file is gone.");
                CloseServiceHandle(svc);
                svc = OpenServiceW(scm, kServiceName, DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
                if (svc) {
                    StopServiceNamed(kServiceName);
                    DeleteService(svc);
                }
            }
        }
        if (svc) CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}

int CmdGuard() {
    g_ppmDwell = false;
    LogLine(L"Startup guard");
    // Under Balanced the power plans belong to Windows. The guard still keeps services pinned.
    const bool plans = gui::ActiveProfile() != gui::Profile::Balanced;
    if (GuardFlag(L"GuardTimer")) HardenTimerPersistent();
    if (GuardFlag(L"GuardPpm") && plans) WriteTweaksEveryScheme(kPpmTweaks, _countof(kPpmTweaks));
    if (GuardFlag(L"GuardStorage")) {
        if (plans) WriteTweaksEveryScheme(kStorageTweaks, _countof(kStorageTweaks));
        PinServiceOff(L"SysMain");
    }
    if (GuardFlag(L"GuardGpu")) {
        for (const auto& t : kGpuTweaks) {
            if (t.kind == GpuTweak::Kind::Service) PinServiceOff(t.serviceName);
        }
        RegSetDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\GameDVR", L"AllowGameDVR", 0);
    }
    if (GuardFlag(L"GuardMemory")) {
        if (gui::LowPower()) RunPowerShell(L"Enable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0", 20000);
        else RunPowerShell(L"Disable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0", 20000);
    }
    return 0;
}

// Writes one power table onto the active scheme and keeps the first-run backup.
int QuietWriteTable(const PpmTweak* table, size_t count, const wchar_t* prefix, const wchar_t* appliedName) {
    DWORD appliedBefore = 0;
    const bool keepSaved = RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, appliedName, appliedBefore) && appliedBefore != 0;
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) return -1;
    int wrote = 0;
    for (size_t i = 0; i < count; ++i) {
        const PpmTweak& t = table[i];
        UnhidePowerSetting(t.subgroup, t.setting);
        DWORD ac = 0, dc = 0;
        const bool hadAc = ReadPowerIndex(scheme, t.subgroup, t.setting, true, ac);
        const bool hadDc = ReadPowerIndex(scheme, t.subgroup, t.setting, false, dc);
        if (hadAc && !keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"%s_%s_ac", prefix, t.alias).c_str(), ac);
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"%s_%s_hadAc", prefix, t.alias).c_str(), 1);
        }
        if (hadDc && !keepSaved) {
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"%s_%s_dc", prefix, t.alias).c_str(), dc);
            RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"%s_%s_hadDc", prefix, t.alias).c_str(), 1);
        }
        const DWORD want = PpmTarget(t);
        const bool acOk = WritePowerIndex(scheme, t.subgroup, t.setting, true, want) ||
                          PowerCfgWriteIndex(t.subgroup, t.setting, want, true);
        const bool dcOk = WritePowerIndex(scheme, t.subgroup, t.setting, false, want) ||
                          PowerCfgWriteIndex(t.subgroup, t.setting, want, false);
        DWORD confirm = 0;
        const bool confirmed = ReadPowerIndex(scheme, t.subgroup, t.setting, true, confirm) && confirm == want;
        if (acOk || dcOk || confirmed) ++wrote;
    }
    PowerSetActiveScheme(nullptr, scheme);
    LocalFree(scheme);
    if (wrote > 0) RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, appliedName, 1);
    return wrote;
}

int QuietWriteGpuPower() {
    const gui::GpuProbeView probe = ProbeGpu();
    NvDrs nv;
    const bool nvOk = probe.nvidia && nv.Open();
    int wrote = 0;
    for (const auto& t : kGpuTweaks) {
        if (!GpuPowerDiffers(t) || !TweakApplies(t, probe)) continue;
        const DWORD want = GpuTarget(t);
        bool ok = false;
        if (t.kind == GpuTweak::Kind::RegDword) {
            if (t.perAdapter) {
                const auto keys = DisplayAdapterKeys(t.vendor);
                int n = 0;
                for (size_t k = 0; k < keys.size(); ++k) {
                    const std::wstring tag = Format(L"%s_%02u", t.alias, static_cast<unsigned>(k));
                    if (WriteRegDwordTracked(tag.c_str(), keys[k].c_str(), t.regName, want)) ++n;
                }
                ok = n > 0;
            } else if (t.regKey && t.regName) {
                ok = WriteRegDwordTracked(t.alias, t.regKey, t.regName, want);
            }
        } else if (t.kind == GpuTweak::Kind::NvDrs) {
            DWORD prev = 0;
            const bool had = nvOk && nv.Get(t.nvId, prev);
            DWORD saved = 0;
            if (had && !RegGetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X_had", t.nvId).c_str(), saved)) {
                RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X", t.nvId).c_str(), prev);
                RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, Format(L"GpuDrs_%08X_had", t.nvId).c_str(), 1);
            }
            ok = nvOk && nv.Set(t.nvId, want);
        }
        if (ok) {
            RememberGpuReadback(t, want, &nv, nvOk);
            ++wrote;
        }
    }
    nv.Close(wrote > 0);
    if (wrote > 0) RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"GpuApplied", 1);
    return wrote;
}

bool ApplyPowerModeImpl(std::wstring& detail) {
    const bool low = gui::LowPower();
    const bool wasBalanced = gui::ActiveProfile() == gui::Profile::Balanced;
    gui::SetChosenProfile(gui::Profile::Performance);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"Profile", 0);

    const bool prevDwell = g_ppmDwell;
    gui::Feed* prevFeed = g_feed;
    g_ppmDwell = false;
    g_feed = nullptr;

    std::wstring planDetail;
    const bool planOk = ActivateModePlan(planDetail);
    const int ppm = QuietWriteTable(kPpmTweaks, _countof(kPpmTweaks), L"Ppm", L"PpmApplied");
    const int storage = QuietWriteTable(kStorageTweaks, _countof(kStorageTweaks), L"Pwr", L"StorageApplied");
    const int gpu = QuietWriteGpuPower();
    const std::wstring afterburner = gui::ApplyAfterburnerPowerMode(low);
    if (low) {
        RunPowerShell(L"Enable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0", 40000);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemCompDisabled", 0);
        PowerCfg(L"-h on");
    } else {
        RunPowerShell(L"Disable-MMAgent -MemoryCompression -ErrorAction SilentlyContinue; exit 0", 40000);
        RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemCompDisabled", 1);
        PowerCfg(L"-h off");
    }
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"MemoryApplied", 1);
    RegSetDword(HKEY_LOCAL_MACHINE, kAppRegKey, L"StorageApplied", 1);
    ApplyNetworkTweaks();
    const int told = TellServiceProfile();
    if (told < 0) {
        if (low) StopInstalledService();
        else StartServiceNamed(kServiceName);
    }

    g_ppmDwell = prevDwell;
    g_feed = prevFeed;

    detail = low ? L"Low power. Power Saver, parked cores, the graphics card free to idle, adapter sleep, and the timer left to Windows."
                 : L"High performance. Ultimate Performance, awake clocks and links, and the timer hold.";
    if (!afterburner.empty()) detail += L" " + afterburner;
    if (!planDetail.empty()) detail += L" " + planDetail + L".";
    if (wasBalanced) detail += L" The tuned profile is on, so these values stay applied.";
    if (ppm < 0) detail += L" The processor plan could not be written.";
    if (gpu == 0 && (ProbeGpu().nvidia || ProbeGpu().amd)) detail += L" No graphics power setting changed.";
    (void)storage;
    LogLine(L"Power mode: " + detail);
    return planOk || ppm > 0;
}

}  // namespace

namespace gui {
void AppendTuneChecks(std::vector<HealthCheck>& out, const std::atomic<bool>* cancelled) {
    FillTuneChecks(out, cancelled);
}
bool ApplyProfile(Profile p, std::wstring& detail) { return ApplyProfileImpl(p, detail); }
bool ApplyPowerMode(std::wstring& detail) { return ApplyPowerModeImpl(detail); }
}  // namespace gui

static bool LooksLikeCli(const std::vector<std::wstring>& args, const Options& opts) {
    if (opts.gui) return false;
    if (opts.cli) return true;
    if (!opts.command.empty()) return true;
    for (const auto& a : args) {
        if (a == L"--help" || a == L"-h" || a == L"/?" || a == L"--version") return true;
    }
    return false;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    if (argv) {
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        LocalFree(argv);
    }

    Options opts;
    const bool parsed = ParseOptions(args, opts);
    if (opts.command == L"service") {
        return RunServiceDispatcher() ? 0 : 1;
    }

    if (!parsed) {
        EnsureConsole();
        PrintHelp();
        return 1;
    }

    const bool allowUnelevated = opts.command == L"help" || opts.command == L"version" || opts.command == L"self-test" ||
                                 opts.command == L"probe";
    if (!allowUnelevated && !IsAdmin()) {
        if (opts.elevated) {
            if (LooksLikeCli(args, opts)) {
                EnsureConsole();
                Err(L"Administrator privileges are required and elevation did not take effect.");
            } else {
                MessageBoxW(nullptr,
                            L"Synchronus must run as administrator, and elevation did not take effect.",
                            L"Synchronus", MB_ICONERROR | MB_OK);
            }
            return 1;
        }
        if (!RelaunchElevated(ElevatedArgs(args))) {
            if (LooksLikeCli(args, opts)) {
                EnsureConsole();
                Err(L"Elevation was declined or failed. Synchronus must run as administrator.");
            } else {
                MessageBoxW(nullptr,
                            L"Synchronus must run as administrator. Approve the UAC prompt and try again.",
                            L"Synchronus", MB_ICONWARNING | MB_OK);
            }
            return 1;
        }
        return 0;
    }

    if (LooksLikeCli(args, opts)) {
        EnsureConsole();
        return RunCli(opts, args);
    }
    return RunGui(opts, args);
}
