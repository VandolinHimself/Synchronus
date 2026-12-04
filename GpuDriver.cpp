// GpuDriver.cpp - current NVIDIA or AMD display driver, without the extras.
//
// NVIDIA: the same device-id lookup GeForce Experience uses. The package is
// unpacked and setup.exe is run as "-s -n Display.Driver Display.PhysX".
// -n is IgnoreReboot in setup.cfg. Naming a package that is not installed
// (MSVCRuntime2017) exits 0xE0E00019. Naming MSVCRuntime2019 when a newer
// Visual C++ runtime is already present exits 0xE6000000, so that package
// is left for setup to include only when it is actually needed.
// AMD: the current Adrenalin package from drivers.amd.com (the version index
// is the small public Chocolatey package; the bytes and the hash come from
// that index, and the file itself is only accepted from drivers.amd.com).
// 7-Zip unpacks it. If 7-Zip is not installed, the official 7-Zip installer
// is downloaded and installed first. pnputil installs the display INF only. The Adrenalin
// installer is never launched, because its silent switch installs the suite.
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <UIAutomation.h>

#include "Gui.h"
#include "Extras.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <cwctype>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "UIAutomationCore.lib")

namespace gui {

std::wstring g_driverStore;
std::wstring g_afterburnerRoot;

std::wstring DefaultDriverStoreDir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", buf, _countof(buf));
    std::wstring root = (n > 0 && n < _countof(buf)) ? buf : L"C:\\ProgramData";
    return root + L"\\Synchronus\\drivers";
}

std::wstring DefaultAfterburnerRoot() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"ProgramFiles(x86)", buf, _countof(buf));
    std::wstring root = (n > 0 && n < _countof(buf)) ? buf : L"C:\\Program Files (x86)";
    return root + L"\\MSI Afterburner";
}

void SetDriverStoreDir(const std::wstring& dir) { g_driverStore = dir; }
void SetAfterburnerRoot(const std::wstring& dir) { g_afterburnerRoot = dir; }

namespace {

constexpr uint64_t kMinPackage = 32ull << 20;
constexpr uint64_t kMaxPackage = (4ull << 30) - (64ull << 20);
constexpr wchar_t kDisplayClass[] =
    L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";

enum class Allow { NvidiaApi, NvidiaFile, AmdFile, Index, SevenZip, Afterburner };

std::wstring Format(const wchar_t* fmt, ...) {
    wchar_t buffer[2048];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    return buffer;
}

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool ContainsI(const std::wstring& hay, const wchar_t* needle) {
    return Lower(hay).find(Lower(needle)) != std::wstring::npos;
}

bool EndsWithI(const std::wstring& s, const wchar_t* suf) {
    const size_t n = wcslen(suf);
    if (s.size() < n) return false;
    return _wcsnicmp(s.c_str() + (s.size() - n), suf, n) == 0;
}

std::wstring SizeText(uint64_t n) {
    wchar_t b[32];
    if (n >= (1ull << 30)) swprintf_s(b, L"%.1f GB", static_cast<double>(n) / 1073741824.0);
    else swprintf_s(b, L"%.0f MB", static_cast<double>(n) / 1048576.0);
    return b;
}

std::string Narrow(const std::wstring& w) {
    std::string s;
    s.reserve(w.size());
    for (wchar_t c : w) {
        if (c > 0 && c < 128) s.push_back(static_cast<char>(c));
    }
    return s;
}

std::wstring Widen(const std::string& s) {
    std::wstring w;
    w.reserve(s.size());
    for (unsigned char c : s) w.push_back(static_cast<wchar_t>(c));
    return w;
}

std::string PercentEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    o.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            o.push_back(static_cast<char>(c));
        } else {
            o.push_back('%');
            o.push_back(hex[c >> 4]);
            o.push_back(hex[c & 15]);
        }
    }
    return o;
}

bool HexEq(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size() || a.empty()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (towlower(a[i]) != towlower(b[i])) return false;
    }
    return true;
}

std::wstring FullPath(const std::wstring& p) {
    wchar_t buf[1024];
    const DWORD n = GetFullPathNameW(p.c_str(), _countof(buf), buf, nullptr);
    if (!n || n >= _countof(buf)) return p;
    return buf;
}

bool IsUnder(const std::wstring& path, const std::wstring& root) {
    std::wstring p = Lower(FullPath(path));
    std::wstring r = Lower(FullPath(root));
    if (r.empty()) return false;
    if (r.back() != L'\\') r.push_back(L'\\');
    return p.size() > r.size() && p.compare(0, r.size(), r) == 0;
}

std::wstring DriverDir() {
    if (!g_driverStore.empty()) return g_driverStore;
    return DefaultDriverStoreDir();
}

void EnsureDir(const std::wstring& path) {
    size_t i = (path.size() >= 2 && path[1] == L':') ? 2 : 0;
    for (; i < path.size(); ++i) {
        if ((path[i] == L'\\' || path[i] == L'/') && i > 2) CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
    }
    CreateDirectoryW(path.c_str(), nullptr);
}

void RemoveTree(const std::wstring& dir) {
    if (!IsUnder(dir, DriverDir())) return;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            const std::wstring full = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
                RemoveTree(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

bool HostAllowed(Allow allow, const std::wstring& host) {
    const std::wstring h = Lower(host);
    switch (allow) {
        case Allow::NvidiaApi:
            return h == L"gfwsl.geforce.com";
        case Allow::NvidiaFile:
            return h == L"download.nvidia.com" || EndsWithI(h, L".download.nvidia.com");
        case Allow::AmdFile:
            return h == L"drivers.amd.com";
        case Allow::Index:
            return h == L"community.chocolatey.org" || h == L"packages.chocolatey.org";
        case Allow::SevenZip:
            return h == L"www.7-zip.org" || h == L"7-zip.org" || h == L"github.com" ||
                   h == L"release-assets.githubusercontent.com";
        case Allow::Afterburner:
            return h == L"ftp.nluug.nl";
    }
    return false;
}

struct HttpOut {
    DWORD status = 0;
    std::wstring finalUrl;
    uint64_t length = 0;
    std::string body;
    bool stopped = false;
};

// sink is called with each chunk. Return false to stop. When sink is empty the
// body is kept, up to maxBytes.
bool Http(Allow allow, const wchar_t* method, const std::wstring& url, bool browser, uint64_t maxBytes,
          const std::function<bool(const BYTE*, DWORD, uint64_t, uint64_t)>& sink, HttpOut& out, std::wstring& err,
          const std::atomic<bool>& stop) {
    out = {};
    if (stop.load()) {
        out.stopped = true;
        return false;
    }
    wchar_t host[256] = {};
    wchar_t path[4096] = {};
    wchar_t extra[2048] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = _countof(path);
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = _countof(extra);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        err = L"The address is not an https vendor URL.";
        return false;
    }
    if (!HostAllowed(allow, host)) {
        err = L"The address is not on the vendor site.";
        return false;
    }

    HINTERNET ses = WinHttpOpen(L"NvBackend/36.0.0.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        err = Format(L"Could not open the network (%lu).", GetLastError());
        return false;
    }
    WinHttpSetTimeouts(ses, 20000, 20000, 60000, 30000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT, 0);
    std::wstring object = path;
    if (extra[0]) object += extra;
    HINTERNET req = con ? WinHttpOpenRequest(con, method, object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                        : nullptr;
    auto close = [&] {
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        if (ses) WinHttpCloseHandle(ses);
    };
    if (!req) {
        err = Format(L"Could not start the request (%lu).", GetLastError());
        close();
        return false;
    }
    DWORD dec = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
    WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &dec, sizeof(dec));
    if (browser) {
        WinHttpAddRequestHeaders(req, L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n", static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        if (allow == Allow::AmdFile) {
            WinHttpAddRequestHeaders(req, L"Referer: https://www.amd.com/en/support/download/drivers.html\r\n",
                                     static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }
    }
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        err = Format(L"The vendor site did not answer (%lu).", GetLastError());
        close();
        return false;
    }

    DWORD sz = sizeof(out.status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &out.status, &sz, WINHTTP_NO_HEADER_INDEX);
    wchar_t lenBuf[64] = {};
    DWORD lenSz = sizeof(lenBuf);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lenSz,
                            WINHTTP_NO_HEADER_INDEX)) {
        out.length = _wcstoui64(lenBuf, nullptr, 10);
    }
    DWORD urlSz = 0;
    WinHttpQueryOption(req, WINHTTP_OPTION_URL, nullptr, &urlSz);
    if (urlSz > sizeof(wchar_t) && urlSz < 4096 * sizeof(wchar_t)) {
        std::wstring final(urlSz / sizeof(wchar_t), L'\0');
        if (WinHttpQueryOption(req, WINHTTP_OPTION_URL, final.data(), &urlSz)) {
            while (!final.empty() && final.back() == L'\0') final.pop_back();
            out.finalUrl = final;
            wchar_t fhost[256] = {};
            URL_COMPONENTS fc{};
            fc.dwStructSize = sizeof(fc);
            fc.lpszHostName = fhost;
            fc.dwHostNameLength = _countof(fhost);
            if (!WinHttpCrackUrl(final.c_str(), 0, 0, &fc) || !HostAllowed(allow, fhost)) {
                err = L"The download was redirected away from the vendor site.";
                close();
                return false;
            }
        }
    }
    if (out.status != 200) {
        err = Format(L"The vendor site returned status %lu.", out.status);
        close();
        return false;
    }
    if (_wcsicmp(method, L"HEAD") == 0) {
        close();
        return true;
    }

    uint64_t got = 0;
    const uint64_t total = out.length;
    for (;;) {
        if (stop.load()) {
            out.stopped = true;
            err = L"Stopped.";
            close();
            return false;
        }
        BYTE buf[64 * 1024];
        DWORD read = 0;
        if (!WinHttpReadData(req, buf, sizeof(buf), &read)) {
            err = Format(L"The download stopped early (%lu).", GetLastError());
            close();
            return false;
        }
        if (read == 0) break;
        if (got + read > maxBytes) {
            err = L"The download is larger than a display-driver package should be.";
            close();
            return false;
        }
        got += read;
        if (sink) {
            if (!sink(buf, read, got, total)) {
                if (stop.load()) {
                    out.stopped = true;
                    err = L"Stopped.";
                } else {
                    err = L"Could not save the download.";
                }
                close();
                return false;
            }
        } else {
            out.body.append(reinterpret_cast<const char*>(buf), read);
        }
    }
    if (total && got != total) {
        err = L"The download ended early.";
        close();
        return false;
    }
    out.length = got ? got : out.length;
    close();
    return true;
}

bool JsonString(const std::string& body, const char* key, std::string& value, size_t from) {
    const std::string pat = std::string("\"") + key + "\"";
    const size_t p = body.find(pat, from);
    if (p == std::string::npos) return false;
    const size_t colon = body.find(':', p + pat.size());
    if (colon == std::string::npos || colon > p + pat.size() + 8) return false;
    size_t i = colon + 1;
    while (i < body.size() && (body[i] == ' ' || body[i] == '\n' || body[i] == '\r' || body[i] == '\t')) ++i;
    if (i + 4 <= body.size() && body.compare(i, 4, "null") == 0) return false;
    if (i >= body.size() || body[i] != '"') return false;
    ++i;
    std::string v;
    while (i < body.size() && body[i] != '"') {
        if (body[i] == '\\' && i + 1 < body.size()) {
            const char n = body[i + 1];
            if (n == '/' || n == '\\' || n == '"') {
                v.push_back(n);
                i += 2;
                continue;
            }
            if (n == 'u' && i + 5 < body.size()) {
                i += 6;
                continue;
            }
        }
        v.push_back(body[i++]);
    }
    if (v.empty()) return false;
    value = std::move(v);
    return true;
}

bool QuotedAfter(const std::string& text, const char* key, std::string& out) {
    const size_t p = text.find(key);
    if (p == std::string::npos) return false;
    const size_t q1 = text.find('\'', p + strlen(key));
    const size_t q2 = text.find('"', p + strlen(key));
    size_t a = std::string::npos;
    char q = 0;
    if (q1 != std::string::npos && (q2 == std::string::npos || q1 < q2)) {
        a = q1;
        q = '\'';
    } else if (q2 != std::string::npos) {
        a = q2;
        q = '"';
    }
    if (a == std::string::npos) return false;
    const size_t b = text.find(q, a + 1);
    if (b == std::string::npos || b <= a + 1) return false;
    out = text.substr(a + 1, b - a - 1);
    return !out.empty();
}

struct Sha256 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<UCHAR> obj;
    bool ok = false;
    Sha256() {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return;
        DWORD len = 0, cb = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&len), sizeof(len), &cb, 0) < 0 || !len)
            return;
        obj.resize(len);
        if (BCryptCreateHash(alg, &hash, obj.data(), len, nullptr, 0, 0) < 0) return;
        ok = true;
    }
    ~Sha256() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    void Add(const void* p, DWORD n) {
        if (ok && n) BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<void*>(p)), n, 0);
    }
    std::wstring Hex() {
        if (!ok) return {};
        UCHAR dig[32];
        if (BCryptFinishHash(hash, dig, sizeof(dig), 0) < 0) return {};
        ok = false;
        wchar_t out[65];
        for (int i = 0; i < 32; ++i) swprintf_s(out + static_cast<size_t>(i) * 2, 3, L"%02x", dig[i]);
        out[64] = 0;
        return out;
    }
};

bool GrabHex(const std::wstring& s, const wchar_t* key, size_t n, std::wstring& out) {
    const std::wstring h = Lower(s);
    const std::wstring k = Lower(key);
    const size_t p = h.find(k);
    if (p == std::wstring::npos || p + k.size() + n > h.size()) return false;
    for (size_t i = 0; i < n; ++i) {
        if (!iswxdigit(h[p + k.size() + i])) return false;
    }
    out = h.substr(p + k.size(), n);
    for (wchar_t& c : out) c = static_cast<wchar_t>(towupper(c));
    return true;
}

struct Pci {
    std::wstring dev, ven, ss, sv;
    bool valid() const { return dev.size() == 4 && ven.size() == 4; }
    bool full() const { return valid() && ss.size() == 4 && sv.size() == 4; }
    std::wstring two() const { return dev + L"_" + ven; }
    std::wstring four() const { return dev + L"_" + ven + L"_" + ss + L"_" + sv; }
};

Pci ParsePci(const std::wstring& id) {
    Pci p;
    GrabHex(id, L"VEN_", 4, p.ven);
    GrabHex(id, L"DEV_", 4, p.dev);
    std::wstring sub;
    if (GrabHex(id, L"SUBSYS_", 8, sub)) {
        p.ss = sub.substr(0, 4);
        p.sv = sub.substr(4, 4);
    }
    return p;
}

void EnrichSubsys(Pci& p, const wchar_t* service) {
    if (!p.valid() || p.full() || !service) return;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\PCI", 0, KEY_READ, &key) != ERROR_SUCCESS)
        return;
    const std::wstring needle = L"VEN_" + p.ven + L"&DEV_" + p.dev + L"&SUBSYS_";
    std::wstring fallbackSs, fallbackSv;
    wchar_t name[256];
    for (DWORD i = 0;; ++i) {
        DWORD n = _countof(name);
        if (RegEnumKeyExW(key, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        std::wstring upper = name;
        for (wchar_t& c : upper) c = static_cast<wchar_t>(towupper(c));
        const size_t at = upper.find(needle);
        if (at == std::wstring::npos || at + needle.size() + 8 > upper.size()) continue;
        const std::wstring sub = upper.substr(at + needle.size(), 8);
        bool digits = true;
        for (wchar_t c : sub)
            if (!iswxdigit(c)) digits = false;
        if (!digits) continue;
        HKEY devKey = nullptr;
        if (RegOpenKeyExW(key, name, 0, KEY_READ, &devKey) != ERROR_SUCCESS) continue;
        wchar_t inst[256];
            bool matched = false;
            for (DWORD j = 0;; ++j) {
                DWORD in = _countof(inst);
                if (RegEnumKeyExW(devKey, j, inst, &in, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                wchar_t svc[64] = {};
                DWORD sz = sizeof(svc);
                if (RegGetValueW(devKey, inst, L"Service", RRF_RT_REG_SZ, nullptr, svc, &sz) == ERROR_SUCCESS &&
                    _wcsicmp(svc, service) == 0) {
                    matched = true;
                    break;
                }
            }
        RegCloseKey(devKey);
        if (matched) {
            p.ss = sub.substr(0, 4);
            p.sv = sub.substr(4, 4);
            RegCloseKey(key);
            return;
        }
        if (fallbackSs.empty()) {
            fallbackSs = sub.substr(0, 4);
            fallbackSv = sub.substr(4, 4);
        }
    }
    RegCloseKey(key);
    if (!fallbackSs.empty()) {
        p.ss = fallbackSs;
        p.sv = fallbackSv;
    }
}

struct Adapter {
    std::wstring name;
    std::wstring installed;
    Pci pci;
    int vendor = 0;  // 1 nv, 2 amd, 3 intel
    bool discrete = false;
    uint64_t memory = 0;
};

bool NameIs(const std::wstring& name, std::initializer_list<const wchar_t*> keys) {
    for (const wchar_t* k : keys)
        if (ContainsI(name, k)) return true;
    return false;
}

std::vector<Adapter> ListAdapters() {
    std::vector<Adapter> out;
    for (int i = 0; i < 32; ++i) {
        wchar_t key[160];
        swprintf_s(key, L"%s\\%04d", kDisplayClass, i);
        wchar_t desc[256] = {};
        DWORD dsz = sizeof(desc);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DriverDesc", RRF_RT_REG_SZ, nullptr, desc, &dsz) != ERROR_SUCCESS)
            continue;
        if (ContainsI(desc, L"Microsoft Basic")) continue;
        Adapter a;
        a.name = desc;
        wchar_t ver[64] = {};
        DWORD vsz = sizeof(ver);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DriverVersion", RRF_RT_REG_SZ, nullptr, ver, &vsz) == ERROR_SUCCESS)
            a.installed = ver;
        wchar_t id[256] = {};
        DWORD isz = sizeof(id);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"MatchingDeviceId", RRF_RT_REG_SZ, nullptr, id, &isz) ==
            ERROR_SUCCESS) {
            a.pci = ParsePci(id);
        }
        wchar_t provider[128] = {};
        DWORD psz = sizeof(provider);
        RegGetValueW(HKEY_LOCAL_MACHINE, key, L"ProviderName", RRF_RT_REG_SZ, nullptr, provider, &psz);
        const std::wstring blob = std::wstring(desc) + L" " + provider;
        if (a.pci.ven == L"10DE" || NameIs(blob, {L"NVIDIA", L"GeForce", L"Quadro"})) a.vendor = 1;
        else if (a.pci.ven == L"1002" || NameIs(blob, {L"AMD", L"Radeon", L"ATI"})) a.vendor = 2;
        else if (a.pci.ven == L"8086" || NameIs(blob, {L"Intel", L"Arc"})) a.vendor = 3;
        else continue;
        if (a.vendor == 1) {
            a.discrete = NameIs(a.name, {L"GeForce", L"RTX", L"GTX", L"Quadro", L"Tesla"});
            EnrichSubsys(a.pci, L"nvlddmkm");
        }         else if (a.vendor == 2) {
            const bool igpu = ContainsI(a.name, L"Ryzen") || (ContainsI(a.name, L"Graphics") && !ContainsI(a.name, L"RX"));
            a.discrete = !igpu && NameIs(a.name, {L"RX", L"Radeon Pro", L"VII", L"Instinct", L"FirePro"});
            EnrichSubsys(a.pci, L"amdkmdag");
        }
        DWORD memSize = sizeof(a.memory);
        RegGetValueW(HKEY_LOCAL_MACHINE, key, L"HardwareInformation.qwMemorySize", RRF_RT_REG_QWORD, nullptr, &a.memory,
                     &memSize);
        out.push_back(std::move(a));
    }
    return out;
}

const Adapter* Pick(const std::vector<Adapter>& all, std::wstring& other) {
    const Adapter* nvD = nullptr;
    const Adapter* nv = nullptr;
    const Adapter* amdD = nullptr;
    const Adapter* amd = nullptr;
    for (const Adapter& a : all) {
        if (a.vendor == 1) {
            if (!nv) nv = &a;
            if (a.discrete && !nvD) nvD = &a;
        } else if (a.vendor == 2) {
            if (!amd) amd = &a;
            if (a.discrete && !amdD) amdD = &a;
        }
    }
    const Adapter* c = nvD ? nvD : nv ? nv : amdD ? amdD : amd;
    if (!c) return nullptr;
    const Adapter* rest = c->vendor == 1 ? (amdD ? amdD : amd) : (nvD ? nvD : nv);
    if (rest) other = rest->name;
    return c;
}

bool IntegratedGpuName(const std::wstring& name) {
    if (ContainsI(name, L"Arc")) return false;
    if (ContainsI(name, L"UHD") || ContainsI(name, L"Iris") || ContainsI(name, L"HD Graphics")) return true;
    if (ContainsI(name, L"Intel")) return true;
    if (ContainsI(name, L"Ryzen")) return true;
    if (ContainsI(name, L"Radeon Graphics") && !ContainsI(name, L"RX")) return true;
    return false;
}

// The PCI-E card, not the integrated GPU. NVIDIA wins when both are present
// because the OC scanner only programs an NVIDIA card.
struct PciGpu {
    std::wstring name;
    std::wstring dev;
    bool nvidia = false;
};

PciGpu DiscretePciGpu() {
    PciGpu out;
    const std::vector<Adapter> all = ListAdapters();
    const Adapter* best = nullptr;
    for (const Adapter& a : all) {
        if (IntegratedGpuName(a.name)) continue;
        const bool nvidiaCard = a.vendor == 1;
        const bool amdCard = a.vendor == 2 && a.discrete;
        if (!nvidiaCard && !amdCard) continue;
        if (!best || (nvidiaCard && best->vendor != 1) ||
            (a.vendor == best->vendor && a.memory > best->memory))
            best = &a;
    }
    if (!best) return out;
    out.name = best->name;
    out.dev = best->pci.dev;
    out.nvidia = best->vendor == 1;
    return out;
}

bool Laptop() {
    SYSTEM_POWER_STATUS ps{};
    if (!GetSystemPowerStatus(&ps)) return false;
    if (ps.BatteryFlag == 128 || ps.BatteryFlag == 255) return false;
    return (ps.BatteryFlag & (1 | 2 | 4 | 8)) != 0;
}

std::wstring OsBuild() {
    wchar_t b[32] = {};
    DWORD sz = sizeof(b);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber",
                     RRF_RT_REG_SZ, nullptr, b, &sz) != ERROR_SUCCESS) {
        return L"22621";
    }
    std::wstring d;
    for (wchar_t c : std::wstring(b))
        if (c >= L'0' && c <= L'9') d.push_back(c);
    return d.empty() ? L"22621" : d;
}

std::wstring FileNameOf(const std::wstring& url) {
    std::wstring path = url;
    const size_t q = path.find(L'?');
    if (q != std::wstring::npos) path.erase(q);
    const size_t s = path.find_last_of(L'/');
    std::wstring name = s == std::wstring::npos ? path : path.substr(s + 1);
    if (name.empty() || name.size() > 160 || name.find(L"..") != std::wstring::npos) name = L"driver.exe";
    for (wchar_t& c : name) {
        if (c == L'\\' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|')
            c = L'_';
    }
    return name;
}

void AddContext(GpuDriverOffer& o, bool laptop, const std::wstring& other) {
    o.laptop = laptop;
    o.otherGpu = other;
    o.note.clear();
    if (o.bytes) o.note = L"About " + SizeText(o.bytes) + L".";
    else if (o.ok) o.note = L"The vendor did not list the package size.";
    if (laptop) o.note += L" This PC reports a battery. Laptops sometimes need the OEM package instead.";
    if (!other.empty()) o.note += L" " + other + L" stays on its current driver.";
}

void CheckSpace(GpuDriverOffer& o) {
    EnsureDir(DriverDir());
    ULARGE_INTEGER avail{};
    if (!GetDiskFreeSpaceExW(DriverDir().c_str(), &avail, nullptr, nullptr)) {
        o.canDownload = false;
        o.error = L"Could not read free space on this drive.";
        return;
    }
    if (o.bytes && (o.bytes < kMinPackage || o.bytes > kMaxPackage)) {
        o.ok = false;
        o.canDownload = false;
        o.error = L"The published package is not a full display driver.";
        return;
    }
    const uint64_t need = o.bytes ? o.bytes * 2 + (1ull << 30) : (4ull << 30);
    if (avail.QuadPart < need) {
        o.canDownload = false;
        o.error = Format(L"Need about %s free. This drive has %s.", SizeText(need).c_str(), SizeText(avail.QuadPart).c_str());
        return;
    }
    o.canDownload = true;
}

void ProbeSize(GpuDriverOffer& o, Allow allow, bool browser, const std::atomic<bool>& stop) {
    HttpOut head;
    std::wstring err;
    if (Http(allow, L"HEAD", o.url, browser, 0, {}, head, err, stop) && head.length) o.bytes = head.length;
}

std::wstring SevenZip() {
    const wchar_t* roots[] = {L"ProgramW6432", L"ProgramFiles"};
    for (const wchar_t* env : roots) {
        wchar_t buf[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(env, buf, _countof(buf));
        if (!n || n >= _countof(buf)) continue;
        const std::wstring path = std::wstring(buf) + L"\\7-Zip\\7z.exe";
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return path;
    }
    const wchar_t* cands[] = {L"C:\\Program Files\\7-Zip\\7z.exe", L"C:\\Program Files (x86)\\7-Zip\\7z.exe"};
    for (const wchar_t* c : cands) {
        if (GetFileAttributesW(c) != INVALID_FILE_ATTRIBUTES) return c;
    }
    wchar_t found[MAX_PATH];
    if (SearchPathW(nullptr, L"7z.exe", nullptr, _countof(found), found, nullptr)) return found;
    return {};
}

struct Proc {
    bool started = false;
    bool timedOut = false;
    DWORD code = 0xFFFFFFFF;
};

Proc RunProcess(const std::wstring& application, const std::wstring& commandLine, const std::wstring& workDir,
                DWORD timeoutMs, bool killOnTimeout, bool noWindow) {
    Proc p;
    if (application.find(L'"') != std::wstring::npos || workDir.find(L'"') != std::wstring::npos) return p;
    std::vector<wchar_t> cmd(commandLine.begin(), commandLine.end());
    cmd.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    const wchar_t* dir = workDir.empty() ? nullptr : workDir.c_str();
    const wchar_t* app = application.empty() ? nullptr : application.c_str();
    const DWORD flags = noWindow ? CREATE_NO_WINDOW : 0;
    if (!CreateProcessW(app, cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, dir, &si, &pi)) return p;
    p.started = true;
    DWORD waited = 0;
    for (;;) {
        const DWORD w = WaitForSingleObject(pi.hProcess, 500);
        if (w == WAIT_OBJECT_0) break;
        waited += 500;
        if (timeoutMs && waited >= timeoutMs) {
            p.timedOut = true;
            if (killOnTimeout) TerminateProcess(pi.hProcess, 1);
            break;
        }
    }
    GetExitCodeProcess(pi.hProcess, &p.code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return p;
}

bool NvidiaOk(DWORD c) { return c == 0 || c == 1 || c == 3010; }

std::wstring CodeText(DWORD c) {
    wchar_t b[32];
    if (c > 255) swprintf_s(b, L"0x%08X", c);
    else swprintf_s(b, L"%lu", c);
    return b;
}

bool JsonUrlFromNvidia(const std::string& body, std::wstring& version, std::wstring& channel, std::wstring& url) {
    const size_t da = body.find("\"DriverAttributes\"");
    const size_t from = da == std::string::npos ? 0 : da;
    std::string v, name, link;
    JsonString(body, "Version", v, from);
    JsonString(body, "Name", name, from);
    if (!JsonString(body, "DownloadURLAdmin", link, from)) JsonString(body, "DownloadURL", link, from);
    if (link.empty()) return false;
    version = Widen(v);
    channel = Widen(name);
    url = Widen(link);
    return url.rfind(L"https://", 0) == 0;
}

bool QueryNvidia(const std::wstring& id, const std::wstring& build, bool laptop, std::wstring& version,
                 std::wstring& channel, std::wstring& url, std::wstring& err, const std::atomic<bool>& stop) {
    const std::string json = std::string("{\"dIDa\":[\"") + Narrow(id) + "\"],\"osC\":\"10.0\",\"osB\":\"" + Narrow(build) +
                             "\",\"is6\":\"1\",\"lg\":\"1033\",\"iLp\":\"" + (laptop ? "1" : "0") +
                             "\",\"prvMd\":\"0\",\"dch\":\"1\",\"upCRD\":\"0\",\"isCRD\":\"0\"}";
    const std::wstring api =
        L"https://gfwsl.geforce.com/nvidia_web_services/controller.gfeclientcontent.NG.php/"
        L"com.nvidia.services.GFEClientContent_NG.getDispDrvrByDevid/" +
        Widen(PercentEncode(json));
    HttpOut res;
    if (!Http(Allow::NvidiaApi, L"GET", api, false, 4ull << 20, {}, res, err, stop)) return false;
    if (!JsonUrlFromNvidia(res.body, version, channel, url)) {
        err = L"NVIDIA did not publish a package for this adapter.";
        return false;
    }
    wchar_t host[256] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || !HostAllowed(Allow::NvidiaFile, host)) {
        err = L"NVIDIA returned a package that is not on its download site.";
        url.clear();
        return false;
    }
    return true;
}

void FillNvidia(GpuDriverOffer& o, const Adapter& a, bool laptop, const std::wstring& other, Feed* feed,
                const std::atomic<bool>& stop) {
    o.vendor = 1;
    o.gpuName = a.name;
    if (!a.installed.empty()) o.installed = L"Windows driver  " + a.installed;
    o.summary = L"Keeps the display driver and PhysX. Leaves out the NVIDIA App, telemetry, ShadowPlay, FrameView, "
                L"and HD audio. The current NVIDIA driver is replaced. 7-Zip is installed first if it is not already "
                L"there. Nothing is installed until you confirm again.";
    if (!a.pci.valid()) {
        o.error = L"The adapter PCI id could not be read.";
        return;
    }
    if (feed) feed->Log(L"Asking NVIDIA for the current driver.");
    const std::wstring build = OsBuild();
    std::wstring err;
    bool got = false;
    if (a.pci.full()) got = QueryNvidia(a.pci.four(), build, laptop, o.version, o.channel, o.url, err, stop);
    if (!got && !stop.load()) {
        std::wstring err2;
        got = QueryNvidia(a.pci.two(), build, laptop, o.version, o.channel, o.url, err2, stop);
        if (!got) err = err.empty() ? err2 : err;
    }
    if (stop.load()) return;
    if (!got) {
        o.error = err.empty() ? L"NVIDIA did not publish a package for this adapter." : err;
        return;
    }
    if (o.channel.empty()) o.channel = L"GeForce Game Ready Driver";
    ProbeSize(o, Allow::NvidiaFile, false, stop);
    if (stop.load()) return;
    o.ok = true;
    CheckSpace(o);
    AddContext(o, laptop, other);
    if (feed) feed->Log(L"NVIDIA published " + o.version + L".");
}

bool ReadFileText(const std::wstring& path, std::string& out) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                 nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<char> buf(256 * 1024);
    DWORD read = 0;
    const BOOL ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr);
    CloseHandle(h);
    if (!ok || !read) return false;
    out.assign(buf.data(), buf.data() + read);
    return true;
}

bool LookupAmdIndex(std::wstring& url, std::wstring& sha, std::wstring& version, std::wstring& err,
                    const std::atomic<bool>& stop) {
    const std::wstring index = L"https://community.chocolatey.org/api/v2/package/amd-software-adrenalin-edition";
    const std::wstring dir = DriverDir();
    EnsureDir(dir);
    const std::wstring nupkg = dir + L"\\amd-index.nupkg";
    const std::wstring unpack = dir + L"\\amd-index";
    RemoveTree(unpack);
    EnsureDir(unpack);
    DeleteFileW(nupkg.c_str());
    HANDLE file = CreateFileW(nupkg.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        err = L"Could not store the AMD version index.";
        return false;
    }
    HttpOut res;
    const bool httpOk = Http(
        Allow::Index, L"GET", index, true, 8ull << 20,
        [&](const BYTE* p, DWORD n, uint64_t, uint64_t) {
            DWORD wrote = 0;
            return WriteFile(file, p, n, &wrote, nullptr) && wrote == n;
        },
        res, err, stop);
    CloseHandle(file);
    if (!httpOk) {
        DeleteFileW(nupkg.c_str());
        if (err.empty()) err = L"The AMD driver index did not respond.";
        return false;
    }
    const Proc tar = RunProcess(L"C:\\Windows\\System32\\tar.exe",
                                L"\"C:\\Windows\\System32\\tar.exe\" -xf \"" + nupkg + L"\" -C \"" + unpack + L"\"", dir,
                                60000, true, true);
    DeleteFileW(nupkg.c_str());
    if (!tar.started || tar.timedOut || tar.code != 0) {
        RemoveTree(unpack);
        err = L"The AMD driver index could not be read.";
        return false;
    }
    std::wstring script;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((unpack + L"\\tools\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (EndsWithI(fd.cFileName, L"chocolateyinstall.ps1")) {
                script = unpack + L"\\tools\\" + fd.cFileName;
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::string text;
    if (script.empty() || !ReadFileText(script, text)) {
        RemoveTree(unpack);
        err = L"The AMD driver index did not name a package.";
        return false;
    }
    RemoveTree(unpack);
    std::string link, hash;
    if (!QuotedAfter(text, "url64", link)) QuotedAfter(text, "url", link);
    QuotedAfter(text, "checksum64", hash);
    url = Widen(link);
    sha = Lower(Widen(hash));
    if (url.rfind(L"https://drivers.amd.com/", 0) != 0) {
        url.clear();
        err = L"The AMD index did not point at an official package.";
        return false;
    }
    const size_t ed = url.find(L"edition-");
    if (ed != std::wstring::npos) {
        const size_t start = ed + 8;
        const size_t end = url.find(L'-', start);
        if (end != std::wstring::npos && end > start) version = url.substr(start, end - start);
    }
    if (sha.size() != 64) sha.clear();
    return true;
}

void FillAmd(GpuDriverOffer& o, const Adapter& a, bool laptop, const std::wstring& other, Feed* feed,
             const std::atomic<bool>& stop) {
    o.vendor = 2;
    o.gpuName = a.name;
    if (!a.installed.empty()) o.installed = L"Windows driver  " + a.installed;
    o.channel = L"AMD Software: Adrenalin Edition";
    o.summary = L"Keeps the AMD display driver only. 7-Zip unpacks the package and Windows installs that display "
                L"driver. Adrenalin, the overlay, Chill, and the rest of the suite are not installed. 7-Zip is "
                L"installed first if it is not already there. If the package cannot be trimmed, nothing is installed.";
    if (feed) feed->Log(L"Asking for the current AMD display driver.");
    std::wstring err;
    if (!LookupAmdIndex(o.url, o.sha256, o.version, err, stop) || stop.load()) {
        if (!stop.load()) o.error = err.empty() ? L"The AMD driver index did not respond." : err;
        return;
    }
    ProbeSize(o, Allow::AmdFile, true, stop);
    if (stop.load()) return;
    o.ok = true;
    CheckSpace(o);
    AddContext(o, laptop, other);
    if (feed) feed->Log(L"AMD published " + (o.version.empty() ? L"the current package" : o.version) + L".");
}

bool LooksLikePe(const std::wstring& path) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                 nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BYTE mag[2] = {};
    DWORD read = 0;
    const BOOL ok = ReadFile(h, mag, 2, &read, nullptr);
    CloseHandle(h);
    return ok && read == 2 && mag[0] == 'M' && mag[1] == 'Z';
}

bool BlockedDir(const wchar_t* name) {
    return ContainsI(name, L"Audio") || ContainsI(name, L"HDMI") || ContainsI(name, L"ACP") || ContainsI(name, L"SAM") ||
           ContainsI(name, L"Wireless") || ContainsI(name, L"AMDLink") || ContainsI(name, L"WVR");
}

bool FileHas(const std::wstring& path, const char* needle) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                 nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<BYTE> buf(256 * 1024);
    DWORD read = 0;
    ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr);
    CloseHandle(h);
    const size_t m = strlen(needle);
    if (read < m) return false;
    auto asciiAt = [&](DWORD i) {
        for (size_t j = 0; j < m; ++j) {
            char c = static_cast<char>(buf[i + j]);
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != needle[j]) return false;
        }
        return true;
    };
    for (DWORD i = 0; i + m <= read; ++i)
        if (asciiAt(i)) return true;
    if (read >= m * 2) {
        for (DWORD i = 0; i + m * 2 <= read; ++i) {
            bool ok = true;
            for (size_t j = 0; j < m; ++j) {
                char c = static_cast<char>(buf[i + j * 2]);
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                if (c != needle[j] || buf[i + j * 2 + 1] != 0) {
                    ok = false;
                    break;
                }
            }
            if (ok) return true;
        }
    }
    return false;
}

void CollectInf(const std::wstring& dir, int depth, std::vector<std::wstring>& infs) {
    if (depth > 6) return;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        const std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (BlockedDir(fd.cFileName)) continue;
            CollectInf(full, depth + 1, infs);
        } else if (EndsWithI(fd.cFileName, L".inf") && full.find(L'"') == std::wstring::npos) {
            infs.push_back(full);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void CollectArchives(const std::wstring& dir, std::vector<std::wstring>& archives) {
    if (archives.size() >= 3) return;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (archives.size() >= 3) break;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        const std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) CollectArchives(full, archives);
        } else if (EndsWithI(fd.cFileName, L".7z") || EndsWithI(fd.cFileName, L".zip")) {
            archives.push_back(full);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

}  // namespace

GpuDriverOffer LookupGpuDriver(Feed* feed, const std::atomic<bool>& stop) {
    GpuDriverOffer o;
    if (stop.load()) return o;
    const std::vector<Adapter> all = ListAdapters();
    bool anyIntel = false;
    bool anyGpu = false;
    for (const Adapter& a : all) {
        if (a.vendor == 3) anyIntel = true;
        if (a.vendor == 1 || a.vendor == 2) anyGpu = true;
    }
    std::wstring other;
    const Adapter* chosen = Pick(all, other);
    if (!chosen) {
        o.error = anyIntel && !anyGpu ? L"Intel graphics stay on the current driver."
                                      : L"No NVIDIA or AMD display adapter was found.";
        if (feed) feed->Log(o.error);
        return o;
    }
    const bool laptop = Laptop();
    if (chosen->vendor == 1) FillNvidia(o, *chosen, laptop, other, feed, stop);
    else FillAmd(o, *chosen, laptop, other, feed, stop);
    if (!o.ok && feed && !o.error.empty()) feed->Log(o.error);
    return o;
}

int DownloadGpuDriver(Feed& feed, GpuDriverOffer& offer, const std::atomic<bool>& stop) {
    if (stop.load() || feed.Cancelled()) return 2;
    if (!offer.ok || offer.url.empty() || !offer.canDownload) {
        offer.error = offer.error.empty() ? L"There is no package to download." : offer.error;
        return 1;
    }
    const Allow allow = offer.vendor == 2 ? Allow::AmdFile : Allow::NvidiaFile;
    const bool browser = offer.vendor == 2;
    wchar_t host[256] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    if (!WinHttpCrackUrl(offer.url.c_str(), 0, 0, &uc) || !HostAllowed(allow, host)) {
        offer.error = L"The package address is not on the vendor site.";
        return 1;
    }
    const std::wstring dir = DriverDir();
    EnsureDir(dir);
    if (dir.find(L'"') != std::wstring::npos) {
        offer.error = L"The driver folder path is not usable.";
        return 1;
    }
    const std::wstring name = FileNameOf(offer.url);
    const std::wstring finalPath = dir + L"\\" + name;
    const std::wstring partial = finalPath + L".partial";
    WIN32_FILE_ATTRIBUTE_DATA existing{};
    if (offer.sha256.empty() && GetFileAttributesExW(finalPath.c_str(), GetFileExInfoStandard, &existing)) {
        const uint64_t have = (static_cast<uint64_t>(existing.nFileSizeHigh) << 32) | existing.nFileSizeLow;
        const bool sizeOk = have >= kMinPackage && (offer.bytes == 0 || have == offer.bytes);
        if (sizeOk && LooksLikePe(finalPath)) {
            offer.file = finalPath;
            offer.bytes = have;
            offer.error.clear();
            feed.Log(L"Using the package already downloaded.");
            feed.Progress(1, 0, 0);
            return 0;
        }
    }
    if (finalPath.find(L'"') != std::wstring::npos) {
        offer.error = L"The package name is not usable.";
        return 1;
    }
    HANDLE file = CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        offer.error = L"Could not create the download file.";
        return 1;
    }
    Sha256 sha;
    const ULONGLONG t0 = GetTickCount64();
    feed.Phase(L"GPU CLEAN", L"downloading the driver package");
    feed.Log(L"Downloading " + (offer.channel.empty() ? L"the driver" : offer.channel) +
             (offer.version.empty() ? L"" : L" " + offer.version) + L".");
    feed.Progress(0, 0, 0);
    HttpOut res;
    std::wstring err;
    const bool ok = Http(
        allow, L"GET", offer.url, browser, kMaxPackage,
        [&](const BYTE* p, DWORD n, uint64_t got, uint64_t total) {
            if (stop.load()) return false;
            DWORD wrote = 0;
            if (!WriteFile(file, p, n, &wrote, nullptr) || wrote != n) return false;
            sha.Add(p, n);
            const uint64_t denom = total ? total : offer.bytes;
            const double elapsed = static_cast<double>(GetTickCount64() - t0) / 1000.0;
            const double frac = denom ? std::min(1.0, static_cast<double>(got) / static_cast<double>(denom)) : 0;
            const double remain = frac > 0.02 ? elapsed * (1.0 - frac) / frac : 0;
            feed.Progress(frac, elapsed, remain);
            return true;
        },
        res, err, stop);
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(partial.c_str());
        if (stop.load() || feed.Cancelled() || res.stopped) return 2;
        offer.error = err.empty() ? L"The download failed." : err;
        return 1;
    }
    const std::wstring digest = sha.Hex();
    if (!offer.sha256.empty() && (digest.empty() || !HexEq(digest, offer.sha256))) {
        DeleteFileW(partial.c_str());
        offer.error = digest.empty() ? L"Could not hash the package." : L"The AMD package hash did not match the published hash.";
        return 1;
    }
    if (!MoveFileExW(partial.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(partial.c_str());
        offer.error = L"Could not finish saving the package.";
        return 1;
    }
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(finalPath.c_str(), GetFileExInfoStandard, &info)) {
        offer.error = L"The package did not save.";
        return 1;
    }
    const uint64_t bytes = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (bytes < kMinPackage || !LooksLikePe(finalPath)) {
        DeleteFileW(finalPath.c_str());
        offer.error = L"The download was not an installer package.";
        return 1;
    }
    offer.file = finalPath;
    offer.bytes = bytes;
    offer.error.clear();
    feed.Progress(1, static_cast<double>(GetTickCount64() - t0) / 1000.0, 0);
    feed.Log(L"Download complete.");
    return 0;
}

// Official 7-Zip 26.05 x64 installer. www.7-zip.org redirects to the GitHub
// release, which redirects to release-assets.githubusercontent.com.
constexpr wchar_t kSevenZipUrl[] = L"https://www.7-zip.org/a/7z2605-x64.exe";

std::wstring EnsureSevenZip(Feed* feed, std::wstring& err) {
    const std::wstring have = SevenZip();
    if (!have.empty()) return have;
    if (feed && feed->Cancelled()) {
        err = L"Stopped.";
        return {};
    }
    if (feed) feed->Phase(L"GPU CLEAN", L"installing 7-Zip");
    if (feed) feed->Log(L"7-Zip is not installed. Downloading the official 7-Zip installer.");
    const std::wstring dir = DriverDir();
    EnsureDir(dir);
    const std::wstring setup = dir + L"\\7z2605-x64.exe";
    DeleteFileW(setup.c_str());
    const HANDLE file = CreateFileW(setup.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        err = L"Could not store the 7-Zip installer.";
        return {};
    }
    std::atomic<bool> stop{false};
    HttpOut res;
    const bool saved = Http(
        Allow::SevenZip, L"GET", kSevenZipUrl, true, 16ull << 20,
        [&](const BYTE* p, DWORD n, uint64_t, uint64_t) {
            if (feed && feed->Cancelled()) {
                stop.store(true);
                return false;
            }
            DWORD wrote = 0;
            return WriteFile(file, p, n, &wrote, nullptr) && wrote == n;
        },
        res, err, stop);
    CloseHandle(file);
    if (!saved || !LooksLikePe(setup)) {
        DeleteFileW(setup.c_str());
        if ((feed && feed->Cancelled()) || res.stopped) err = L"Stopped.";
        else if (err.empty()) err = L"The 7-Zip installer could not be downloaded.";
        return {};
    }
    if (feed) feed->Log(L"Installing 7-Zip.");
    const std::wstring cmd = L"\"" + setup + L"\" /S";
    const Proc installed = RunProcess(setup, cmd, dir, 5u * 60u * 1000u, true, true);
    DeleteFileW(setup.c_str());
    if (!installed.started) {
        err = L"The 7-Zip installer did not start.";
        return {};
    }
    if (installed.timedOut || installed.code != 0) {
        err = L"7-Zip did not install (" + CodeText(installed.code) + L").";
        return {};
    }
    const std::wstring ready = SevenZip();
    if (ready.empty()) {
        err = L"7-Zip installed, but 7z.exe was not found.";
        return {};
    }
    if (feed) feed->Log(L"7-Zip is installed.");
    return ready;
}

int InstallTrimmedGpuDriver(Feed& feed, GpuDriverOffer& offer) {
    if (offer.file.empty() || !IsUnder(offer.file, DriverDir()) || !LooksLikePe(offer.file)) {
        offer.error = L"There is no downloaded package to install.";
        return 1;
    }
    const std::wstring dir = DriverDir();
    feed.Phase(L"GPU CLEAN", L"installing the trimmed driver");
    feed.Narrate(L"Installing", L"The display may flicker. This can take several minutes.");

    if (offer.vendor == 1) {
        // Display.Driver and Display.PhysX only. MSVCRuntime2019's own check
        // refuses to install over a newer runtime already on the machine, and
        // an explicitly named package that fails that check aborts the whole
        // install with 0xE6000000. Left unnamed, setup skips it when present
        // and installs it when missing. -n is setup.cfg's IgnoreReboot option.
        const std::wstring keep = L"Display.Driver Display.PhysX";
        std::wstring zipErr;
        const std::wstring seven = EnsureSevenZip(&feed, zipErr);
        if (seven.empty()) {
            offer.error = zipErr.empty() ? L"7-Zip could not be installed, so the NVIDIA package cannot be trimmed." : zipErr;
            return 1;
        }
        const std::wstring unpack = dir + L"\\nvidia-unpack";
        RemoveTree(unpack);
        EnsureDir(unpack);
        feed.Progress(0.05, 0, 0);
        feed.Log(L"Unpacking the NVIDIA package.");
        const std::wstring xcmd = L"\"" + seven + L"\" x -y -o\"" + unpack + L"\" \"" + offer.file + L"\"";
        const Proc unzip = RunProcess(seven, xcmd, dir, 20u * 60u * 1000u, true, true);
        const std::wstring setup = unpack + L"\\setup.exe";
        if (!unzip.started || unzip.timedOut || (unzip.code != 0 && unzip.code != 1) ||
            GetFileAttributesW(setup.c_str()) == INVALID_FILE_ATTRIBUTES) {
            RemoveTree(unpack);
            offer.error = L"The NVIDIA package could not be unpacked.";
            return 1;
        }
        feed.Progress(0.4, 0, 0);
        feed.Log(L"NVIDIA setup, display driver and PhysX only.");
        const std::wstring setupLog = dir + L"\\nvidia-setup.log";
        RemoveTree(setupLog);
        const std::wstring cmd = L"\"" + setup + L"\" -s -n " + keep + L" -log:" + setupLog + L" -loglevel:6";
        const Proc p = RunProcess(setup, cmd, unpack, 25u * 60u * 1000u, false, false);
        if (!p.started) {
            offer.error = Format(L"NVIDIA setup did not start (%lu).", GetLastError());
            return 1;
        }
        if (p.timedOut) {
            offer.error = L"NVIDIA setup is still running after 25 minutes. It was left running.";
            return 1;
        }
        if (NvidiaOk(p.code)) {
            feed.Progress(1, 0, 0);
            feed.Log(L"NVIDIA setup finished (" + CodeText(p.code) + L"). Restart to finish the driver.");
            offer.error.clear();
            RemoveTree(unpack);
            return 0;
        }
        RemoveTree(unpack);
        offer.error = L"NVIDIA setup failed (" + CodeText(p.code) +
                      L"). The NVIDIA App was not installed. The setup log is " + setupLog + L".";
        return 1;
    }

    std::wstring zipErr;
    const std::wstring seven = EnsureSevenZip(&feed, zipErr);
    if (seven.empty()) {
        offer.error = zipErr.empty() ? L"7-Zip could not be installed, so the AMD package was not opened. It is saved at " +
                                       offer.file + L"."
                                 : zipErr + L" The package is saved at " + offer.file + L".";
        return 1;
    }
    const std::wstring unpack = dir + L"\\amd-unpack";
    RemoveTree(unpack);
    EnsureDir(unpack);
    feed.Log(L"Unpacking the AMD package. The Adrenalin installer is not run.");
    const std::wstring cmd = L"\"" + seven + L"\" x -y -o\"" + unpack + L"\" \"" + offer.file + L"\"";
    const Proc unzip = RunProcess(seven, cmd, dir, 15u * 60u * 1000u, true, true);
    if (!unzip.started || unzip.timedOut || (unzip.code != 0 && unzip.code != 1)) {
        RemoveTree(unpack);
        offer.error = L"The AMD package could not be unpacked. It is saved at " + offer.file +
                      L". Run it and choose Driver Only.";
        return 1;
    }
    std::vector<std::wstring> inners;
    CollectArchives(unpack, inners);
    int n = 0;
    for (const std::wstring& arc : inners) {
        const std::wstring sub = unpack + L"\\inner" + std::to_wstring(++n);
        EnsureDir(sub);
        const std::wstring icmd = L"\"" + seven + L"\" x -y -o\"" + sub + L"\" \"" + arc + L"\"";
        RunProcess(seven, icmd, dir, 15u * 60u * 1000u, true, true);
    }
    std::vector<std::wstring> infs;
    CollectInf(unpack, 0, infs);
    std::vector<std::wstring> hits;
    for (const std::wstring& inf : infs) {
        if (!IsUnder(inf, unpack)) continue;
        if (FileHas(inf, "amdkmdag")) hits.push_back(inf);
    }
    std::vector<std::wstring> display;
    for (const std::wstring& inf : hits)
        if (ContainsI(inf, L"\\display\\")) display.push_back(inf);
    const std::vector<std::wstring>& use = display.empty() ? hits : display;
    if (use.empty()) {
        RemoveTree(unpack);
        offer.error = L"The AMD package unpacked, but no display driver was inside. The package is saved at " +
                      offer.file + L".";
        return 1;
    }
    const std::wstring pnputil = L"C:\\Windows\\System32\\pnputil.exe";
    bool any = false;
    DWORD last = 0xFFFFFFFF;
    const size_t limit = std::min<size_t>(use.size(), 4);
    for (size_t i = 0; i < limit; ++i) {
        const std::wstring& inf = use[i];
        feed.Log(L"Installing display driver " + inf.substr(inf.find_last_of(L'\\') + 1) + L".");
        const std::wstring pcmd = L"\"" + pnputil + L"\" /add-driver \"" + inf + L"\" /install";
        const Proc p = RunProcess(pnputil, pcmd, dir, 10u * 60u * 1000u, false, true);
        if (!p.started) continue;
        if (p.timedOut) {
            RemoveTree(unpack);
            offer.error = L"The display-driver install is still running. It was left running.";
            return 1;
        }
        last = p.code;
        if (p.code == 0 || p.code == 3010) any = true;
    }
    RemoveTree(unpack);
    if (!any) {
        offer.error = L"The AMD display driver did not install (" + CodeText(last) + L").";
        return 1;
    }
    feed.Log(L"AMD display driver installed. Restart to finish it. Adrenalin was not installed.");
    offer.error.clear();
    return 0;
}

std::wstring ProgramFilesX86() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"ProgramFiles(x86)", buf, _countof(buf));
    if (n > 0 && n < _countof(buf)) return buf;
    return L"C:\\Program Files (x86)";
}

bool FileExists(const std::wstring& path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring TrimSlash(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
}

std::wstring AfterburnerInstallDir() {
    if (g_afterburnerRoot.empty() || g_afterburnerRoot.find(L'"') != std::wstring::npos) return {};
    std::wstring root = TrimSlash(g_afterburnerRoot);
    const size_t slash = root.find_last_of(L"\\/");
    std::wstring leaf = slash == std::wstring::npos ? root : root.substr(slash + 1);
    for (wchar_t& c : leaf) c = static_cast<wchar_t>(towlower(c));
    if (leaf != L"msi afterburner") root += L"\\MSI Afterburner";
    return root;
}

std::wstring AfterburnerExe() {
    if (!g_afterburnerRoot.empty()) {
        const std::wstring root = TrimSlash(g_afterburnerRoot);
        const std::wstring direct = root + L"\\MSIAfterburner.exe";
        if (FileExists(direct)) return direct;
        const std::wstring nested = root + L"\\MSI Afterburner\\MSIAfterburner.exe";
        if (FileExists(nested)) return nested;
        const std::wstring dest = AfterburnerInstallDir();
        if (FileExists(dest + L"\\MSIAfterburner.exe")) return dest + L"\\MSIAfterburner.exe";
    }
    const std::wstring path = ProgramFilesX86() + L"\\MSI Afterburner\\MSIAfterburner.exe";
    return FileExists(path) ? path : L"";
}

std::wstring RtssExe() {
    const std::wstring path = ProgramFilesX86() + L"\\RivaTuner Statistics Server\\RTSS.exe";
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES ? path : L"";
}

bool WriteTextFile(const std::wstring& path, const std::string& text) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const BOOL ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr);
    CloseHandle(h);
    return ok && wrote == text.size();
}

// Replaces the first line in [Settings] that begins with key. Afterburner's
// shipped file uses "Key = value".
bool SetCfgKey(std::string& text, const char* key, const char* value) {
    const std::string name = key;
    size_t at = text.find(std::string("\n") + name);
    if (at == std::string::npos && text.compare(0, name.size(), name) == 0) at = 0;
    else if (at != std::string::npos) ++at;
    else return false;
    const size_t end = text.find('\n', at);
    const size_t count = (end == std::string::npos ? text.size() : end) - at;
    text.replace(at, count, name + " = " + value);
    return true;
}

bool UpsertCfgKey(std::string& text, const char* key, const char* value) {
    if (SetCfgKey(text, key, value)) return true;
    const std::string line = std::string(key) + " = " + value;
    const size_t at = text.find("[Settings]");
    if (at == std::string::npos) {
        text = "[Settings]\r\n" + line + "\r\n" + text;
        return true;
    }
    const size_t nl = text.find('\n', at);
    if (nl == std::string::npos) text += "\r\n" + line + "\r\n";
    else text.insert(nl + 1, line + "\r\n");
    return true;
}

void ConfigureAfterburner(const std::wstring& exe) {
    const size_t slash = exe.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    const std::wstring cfg = exe.substr(0, slash) + L"\\MSIAfterburner.cfg";
    std::string text;
    if (!ReadFileText(cfg, text)) return;
    // Synchronus owns the logon start and passes the saved profile. Afterburner's
    // own startup entry would launch it again with no profile and ignore the second start.
    UpsertCfgKey(text, "StartWithWindows", "0");
    UpsertCfgKey(text, "StartMinimized", "1");
    UpsertCfgKey(text, "RememberSettings", "1");
    UpsertCfgKey(text, "RestoreAfterSuspendedMode", "1");
    UpsertCfgKey(text, "StartupViaTaskScheduler", "0");
    UpsertCfgKey(text, "StartupDelay", "0");
    UpsertCfgKey(text, "UnlockVoltageControl", "1");
    UpsertCfgKey(text, "UnlockVoltageMonitoring", "1");
    UpsertCfgKey(text, "FirstRun", "0");
    UpsertCfgKey(text, "EnableServer", "1");
    WriteTextFile(cfg, text);
}

std::wstring XmlEscape(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        switch (c) {
            case L'&': out += L"&amp;"; break;
            case L'<': out += L"&lt;"; break;
            case L'>': out += L"&gt;"; break;
            case L'"': out += L"&quot;"; break;
            default: out += c; break;
        }
    }
    return out;
}

std::wstring CurrentUserSam() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    std::vector<BYTE> buf(len ? len : 1);
    if (!len || !GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
        CloseHandle(token);
        return {};
    }
    CloseHandle(token);
    wchar_t name[256]{};
    wchar_t domain[256]{};
    DWORD nameN = _countof(name);
    DWORD domainN = _countof(domain);
    SID_NAME_USE use = SidTypeUnknown;
    if (!LookupAccountSidW(nullptr, reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, name, &nameN, domain, &domainN, &use))
        return {};
    if (domain[0] == 0) return name;
    return std::wstring(domain) + L"\\" + name;
}

bool WriteUtf16File(const std::wstring& path, const std::wstring& text) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const unsigned char bom[] = {0xFF, 0xFE};
    DWORD wrote = 0;
    const BOOL mark = WriteFile(h, bom, sizeof(bom), &wrote, nullptr);
    const BOOL body = WriteFile(h, text.data(), static_cast<DWORD>(text.size() * sizeof(wchar_t)), &wrote, nullptr);
    CloseHandle(h);
    return mark && body;
}

// A logon task whose command and arguments stay separate. schtasks /TR drops
// the profile argument when the executable path contains spaces, and a task
// created without an interactive user runs where the driver will not take the curve.
bool ScheduleInteractive(const wchar_t* task, const std::wstring& exe, const std::wstring& arguments) {
    const std::wstring user = CurrentUserSam();
    if (user.empty() || exe.empty()) return false;
    const size_t slash = exe.find_last_of(L"\\/");
    const std::wstring dir = slash == std::wstring::npos ? L"" : exe.substr(0, slash);
    const std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.3\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <RegistrationInfo><Description>Synchronus starts this program at logon and applies the saved overclock.</Description></RegistrationInfo>\r\n"
        L"  <Triggers><LogonTrigger><Enabled>true</Enabled><UserId>" + XmlEscape(user) +
        L"</UserId><Delay>PT15S</Delay></LogonTrigger></Triggers>\r\n"
        L"  <Principals><Principal><UserId>" + XmlEscape(user) +
        L"</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
        L"  <Settings>\r\n"
        L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        L"    <AllowHardTerminate>false</AllowHardTerminate>\r\n"
        L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
        L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
        L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        L"    <Enabled>true</Enabled>\r\n"
        L"    <Hidden>false</Hidden>\r\n"
        L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        L"    <Priority>6</Priority>\r\n"
        L"  </Settings>\r\n"
        L"  <Actions><Exec><Command>" + XmlEscape(exe) + L"</Command><Arguments>" + XmlEscape(arguments) +
        L"</Arguments><WorkingDirectory>" + XmlEscape(dir) + L"</WorkingDirectory></Exec></Actions>\r\n"
        L"</Task>\r\n";
    wchar_t temp[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, temp);
    if (n == 0 || n >= MAX_PATH) return false;
    const std::wstring xmlPath = std::wstring(temp) + L"Synchronus-logon-task.xml";
    if (!WriteUtf16File(xmlPath, xml)) return false;
    const std::wstring sch = L"C:\\Windows\\System32\\schtasks.exe";
    const std::wstring args = L"\"" + sch + L"\" /Create /F /TN \"" + std::wstring(task) + L"\" /XML \"" + xmlPath + L"\"";
    const Proc p = RunProcess(sch, args, L"", 20000, true, true);
    DeleteFileW(xmlPath.c_str());
    return p.started && !p.timedOut && p.code == 0;
}

void DeleteLogonTask(const wchar_t* task) {
    const std::wstring sch = L"C:\\Windows\\System32\\schtasks.exe";
    const std::wstring args = L"\"" + sch + L"\" /Delete /F /TN \"" + std::wstring(task) + L"\"";
    RunProcess(sch, args, L"", 15000, true, true);
}

struct Started {
    HANDLE process = nullptr;
    HANDLE thread = nullptr;
    DWORD pid = 0;
    bool ok = false;
};

Started StartShown(const std::wstring& exe, const std::wstring& args) {
    Started s;
    std::wstring cmd = L"\"" + exe + L"\"";
    if (!args.empty()) cmd += L" " + args;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    const size_t slash = exe.find_last_of(L"\\/");
    const std::wstring dir = slash == std::wstring::npos ? L"" : exe.substr(0, slash);
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
        return s;
    }
    s.process = pi.hProcess;
    s.thread = pi.hThread;
    s.pid = pi.dwProcessId;
    s.ok = true;
    return s;
}

void CloseStarted(Started& s) {
    if (s.thread) CloseHandle(s.thread);
    if (s.process) CloseHandle(s.process);
    s = {};
}

BOOL CALLBACK ClosePidWindow(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == static_cast<DWORD>(lp)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
    return TRUE;
}

// The scanner is a dialog. Opening it does not start the test. Scan is
// button 1001, and the live log is the rich-edit control 1007.
namespace {

HWND FindScannerWindow(DWORD pid) {
    struct Hit {
        DWORD pid;
        HWND hwnd;
    } hit{pid, nullptr};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* hit = reinterpret_cast<Hit*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != hit->pid || !IsWindowVisible(hwnd)) return TRUE;
            wchar_t title[256]{};
            GetWindowTextW(hwnd, title, 256);
            if (wcsncmp(title, L"MSI Overclocking Scanner", 24) == 0) {
                hit->hwnd = hwnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&hit));
    return hit.hwnd;
}

std::wstring ButtonLabel(HWND dlg, int id) {
    const HWND btn = dlg ? GetDlgItem(dlg, id) : nullptr;
    if (!btn) return {};
    wchar_t buf[64]{};
    GetWindowTextW(btn, buf, 64);
    return buf;
}

struct UiAuto {
    IUIAutomation* uia = nullptr;
    HRESULT com = E_FAIL;
    UiAuto() {
        com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))))
            uia = nullptr;
    }
    ~UiAuto() {
        if (uia) uia->Release();
        if (com == S_OK || com == S_FALSE) CoUninitialize();
    }
    UiAuto(const UiAuto&) = delete;
    UiAuto& operator=(const UiAuto&) = delete;

    std::wstring Name(HWND hwnd, const wchar_t* autoId) const {
        if (!uia || !hwnd || !autoId) return {};
        IUIAutomationElement* root = nullptr;
        if (FAILED(uia->ElementFromHandle(hwnd, &root)) || !root) return {};
        VARIANT id;
        VariantInit(&id);
        id.vt = VT_BSTR;
        id.bstrVal = SysAllocString(autoId);
        IUIAutomationCondition* cond = nullptr;
        std::wstring text;
        if (id.bstrVal && SUCCEEDED(uia->CreatePropertyCondition(UIA_AutomationIdPropertyId, id, &cond)) && cond) {
            IUIAutomationElement* el = nullptr;
            if (SUCCEEDED(root->FindFirst(TreeScope_Descendants, cond, &el)) && el) {
                BSTR name = nullptr;
                if (SUCCEEDED(el->get_CurrentName(&name)) && name) {
                    text.assign(name, SysStringLen(name));
                    SysFreeString(name);
                }
                el->Release();
            }
            cond->Release();
        }
        VariantClear(&id);
        root->Release();
        return text;
    }
};

size_t LastAt(const std::wstring& text, const wchar_t* needle) {
    return needle ? text.rfind(needle) : std::wstring::npos;
}

void KeepLater(size_t& slot, size_t at) {
    if (at != std::wstring::npos && (slot == std::wstring::npos || at > slot)) slot = at;
}

// 1 exported or succeeded, -1 failed or cancelled, 0 still going.
// A later line wins, so a failed start that is followed by a real scan is not a failure.
int ScanOutcome(const std::wstring& report) {
    size_t good = std::wstring::npos;
    size_t bad = std::wstring::npos;
    size_t started = std::wstring::npos;
    KeepLater(good, LastAt(report, L"Overclocked curve exported"));
    KeepLater(good, LastAt(report, L"Scan succeeded"));
    KeepLater(bad, LastAt(report, L"Scan failed"));
    KeepLater(bad, LastAt(report, L"Scan cancelled"));
    KeepLater(bad, LastAt(report, L"Failed to start scanning"));
    KeepLater(started, LastAt(report, L"Start scanning"));
    KeepLater(started, LastAt(report, L"Resume scanning"));
    KeepLater(started, LastAt(report, L"Scanning point"));
    if (bad != std::wstring::npos && (started == std::wstring::npos || bad > started) &&
        (good == std::wstring::npos || bad > good))
        return -1;
    if (good != std::wstring::npos && (bad == std::wstring::npos || good > bad)) return 1;
    return 0;
}

double ScanPointFrac(const std::wstring& report) {
    const wchar_t* key = L"Scanning point ";
    const size_t at = report.rfind(key);
    if (at == std::wstring::npos) return -1;
    const wchar_t* p = report.c_str() + at + wcslen(key);
    int cur = 0;
    if (*p < L'0' || *p > L'9') return -1;
    while (*p >= L'0' && *p <= L'9') {
        cur = cur * 10 + (*p - L'0');
        ++p;
    }
    if (wcsncmp(p, L" of ", 4) != 0) return -1;
    p += 4;
    int total = 0;
    if (*p < L'0' || *p > L'9') return -1;
    while (*p >= L'0' && *p <= L'9') {
        total = total * 10 + (*p - L'0');
        ++p;
    }
    if (total <= 0) return -1;
    return static_cast<double>(cur) / static_cast<double>(total);
}

// Afterburner's control memory is the 32-bit layout shipped with 4.6.6:
// 36-byte header, command at byte 32, 3760-byte GPU entries, id at byte 3500.
constexpr DWORD kMacmSig = 0x4D41434D;
constexpr DWORD kMacmFlush = 0x00AB0001;
constexpr DWORD kMacmHeader = 36;
constexpr DWORD kMacmEntry = 3760;
constexpr DWORD kMacmId = 3500;
constexpr DWORD kMacmPoints = 276 + 4;

DWORD ReadDword(const void* p) {
    DWORD v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

void PreferHighPerformanceGpu(const std::wstring& exePath) {
    if (exePath.empty()) return;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    const wchar_t value[] = L"GpuPreference=2;";
    RegSetValueExW(key, exePath.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(value), sizeof(value));
    RegCloseKey(key);
}

std::wstring ComboItem(HWND combo, int index) {
    const LRESULT n = SendMessageW(combo, CB_GETLBTEXTLEN, index, 0);
    if (n <= 0 || n > 400) return {};
    std::wstring text(static_cast<size_t>(n), L'\0');
    if (SendMessageW(combo, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(text.data())) == CB_ERR) return {};
    while (!text.empty() && text.back() == L'\0') text.pop_back();
    return text;
}

bool DiscreteGpuLabel(const std::wstring& text) {
    if (text.empty() || IntegratedGpuName(text)) return false;
    return ContainsI(text, L"NVIDIA") || ContainsI(text, L"GeForce") || ContainsI(text, L"RTX") ||
           ContainsI(text, L"GTX") || ContainsI(text, L"Quadro") || ContainsI(text, L"Radeon RX") ||
           ContainsI(text, L"RX ") || ContainsI(text, L"Arc");
}

// 1 = the PCI-E card is selected, -1 = the list only has integrated graphics, 0 = no GPU list.
int SelectPciGpu(HWND root, const std::wstring& name, std::wstring& chosen) {
    if (!root) return 0;
    struct Pick {
        const std::wstring* want;
        std::wstring* chosen;
        int result;
    } pick{&name, &chosen, 0};
    EnumChildWindows(
        root,
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* pick = reinterpret_cast<Pick*>(lp);
            wchar_t cls[64]{};
            GetClassNameW(hwnd, cls, 64);
            if (_wcsicmp(cls, L"ComboBox") != 0 && _wcsicmp(cls, L"ComboBoxEx32") != 0) return TRUE;
            const int count = static_cast<int>(SendMessageW(hwnd, CB_GETCOUNT, 0, 0));
            if (count <= 0 || count > 32) return TRUE;
            int best = -1;
            std::wstring bestText;
            int integrated = 0;
            int gpuItems = 0;
            const std::wstring& want = *pick->want;
            for (int i = 0; i < count; ++i) {
                const std::wstring item = ComboItem(hwnd, i);
                const bool discrete = DiscreteGpuLabel(item);
                const bool igpu = IntegratedGpuName(item);
                if (!discrete && !igpu) continue;
                ++gpuItems;
                if (igpu) {
                    ++integrated;
                    continue;
                }
                const bool named = !want.empty() && item.size() >= 4 &&
                                   (ContainsI(item, want.c_str()) || ContainsI(want, item.c_str()));
                if (best < 0 || named) {
                    best = i;
                    bestText = item;
                    if (named) break;
                }
            }
            if (gpuItems == 0) return TRUE;
            if (best < 0) {
                if (integrated > 0) pick->result = -1;
                return TRUE;
            }
            if (static_cast<int>(SendMessageW(hwnd, CB_GETCURSEL, 0, 0)) != best) {
                SendMessageW(hwnd, CB_SETCURSEL, best, 0);
                const HWND parent = GetParent(hwnd);
                SendMessageW(parent ? parent : GetAncestor(hwnd, GA_ROOT), WM_COMMAND,
                             MAKEWPARAM(GetDlgCtrlID(hwnd), CBN_SELCHANGE), reinterpret_cast<LPARAM>(hwnd));
            }
            *pick->chosen = bestText;
            pick->result = 1;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&pick));
    return pick.result;
}

HWND FindAfterburnerWindow(DWORD pid) {
    struct Hit {
        DWORD pid;
        HWND hwnd;
    } hit{pid, nullptr};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* hit = reinterpret_cast<Hit*>(lp);
            DWORD windowPid = 0;
            GetWindowThreadProcessId(hwnd, &windowPid);
            wchar_t title[256]{};
            GetWindowTextW(hwnd, title, 256);
            if (wcsncmp(title, L"MSI Afterburner", 15) != 0) return TRUE;
            if (!hit->hwnd || windowPid == hit->pid) hit->hwnd = hwnd;
            if (windowPid == hit->pid) return FALSE;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&hit));
    return hit.hwnd;
}

struct CurveApply {
    bool flushed = false;
    std::string gpuId;
};

CurveApply FlushScannedCurve(DWORD pid, const std::wstring& devId) {
    CurveApply out;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Global\\Access_MACMSharedMemory");
    bool own = false;
    auto lock = [&] {
        if (!mutex) return true;
        const DWORD w = WaitForSingleObject(mutex, 5000);
        own = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        return own;
    };
    auto unlock = [&] {
        if (own && mutex) {
            ReleaseMutex(mutex);
            own = false;
        }
    };
    if (!lock()) {
        if (mutex) CloseHandle(mutex);
        return out;
    }
    const HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"MACMSharedMemory");
    BYTE* base = map ? static_cast<BYTE*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0)) : nullptr;
    if (!base || ReadDword(base) != kMacmSig || ReadDword(base + 8) < kMacmHeader) {
        unlock();
        if (base) UnmapViewOfFile(base);
        if (map) CloseHandle(map);
        if (mutex) CloseHandle(mutex);
        return out;
    }
    const DWORD gpus = ReadDword(base + 12);
    const DWORD entry = ReadDword(base + 16);
    if (entry == kMacmEntry) {
        for (DWORD i = 0; i < gpus; ++i) {
            BYTE* gpu = base + kMacmHeader + i * entry;
            const char* id = reinterpret_cast<const char*>(gpu + kMacmId);
            if (std::strncmp(id, "VEN_10DE", 8) != 0) continue;
            const DWORD points = ReadDword(gpu + kMacmPoints);
            if (!points) continue;
            std::wstring wide;
            for (size_t n = 0; id[n] && n < 220; ++n) wide.push_back(static_cast<wchar_t>(id[n]));
            const bool match = devId.size() == 4 && ContainsI(wide, (L"DEV_" + devId).c_str());
            if (out.gpuId.empty() || match) out.gpuId.assign(id, strnlen(id, 220));
            if (match) break;
        }
    }
    memcpy(base + 32, &kMacmFlush, sizeof(kMacmFlush));
    unlock();
    const UINT msg = RegisterWindowMessageW(L"MACMCmdNotification");
    const HWND hwnd = FindAfterburnerWindow(pid);
    if (hwnd && msg) PostMessageW(hwnd, msg, 0, 0);
    for (int i = 0; i < 80; ++i) {
        Sleep(100);
        if (!lock()) continue;
        const DWORD cmd = ReadDword(base + 32);
        unlock();
        if (cmd == 0) {
            out.flushed = true;
            break;
        }
    }
    UnmapViewOfFile(base);
    CloseHandle(map);
    if (mutex) CloseHandle(mutex);
    return out;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string cur;
    for (char c : text) {
        if (c == '\n') {
            if (!cur.empty() && cur.back() == '\r') cur.pop_back();
            lines.push_back(std::move(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        if (cur.back() == '\r') cur.pop_back();
        lines.push_back(std::move(cur));
    }
    return lines;
}

std::string JoinLines(const std::vector<std::string>& lines, bool crlf) {
    std::string out;
    const char* nl = crlf ? "\r\n" : "\n";
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i) out += nl;
        out += lines[i];
    }
    if (!lines.empty()) out += nl;
    return out;
}

int FindHeader(const std::vector<std::string>& lines, const char* name) {
    const std::string header = std::string("[") + name + "]";
    for (int i = 0; i < static_cast<int>(lines.size()); ++i)
        if (lines[i] == header) return i;
    return -1;
}

int NextHeader(const std::vector<std::string>& lines, int start) {
    for (int i = start + 1; i < static_cast<int>(lines.size()); ++i)
        if (!lines[i].empty() && lines[i][0] == '[') return i;
    return static_cast<int>(lines.size());
}

bool SplitKv(const std::string& line, std::string& key, std::string& value) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] == '[' || line[i] == ';' || line[i] == '#') return false;
    const size_t start = i;
    while (i < line.size() && line[i] != '=' && line[i] != ' ' && line[i] != '\t') ++i;
    key = line.substr(start, i - start);
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (key.empty() || i >= line.size() || line[i] != '=') return false;
    ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    value = line.substr(i);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) value.pop_back();
    return true;
}

bool FanKey(const std::string& key) { return key.size() >= 3 && key.compare(0, 3, "Fan") == 0; }

void PutKey(std::vector<std::string>& lines, const char* section, const std::string& line) {
    std::string key, value;
    if (!SplitKv(line, key, value)) return;
    const std::string stored = key + "=" + value;
    int start = FindHeader(lines, section);
    if (start < 0) {
        int at = FindHeader(lines, "Defaults");
        if (at < 0) at = static_cast<int>(lines.size());
        lines.insert(lines.begin() + at, stored);
        lines.insert(lines.begin() + at, std::string("[") + section + "]");
        return;
    }
    int end = NextHeader(lines, start);
    for (int i = start + 1; i < end; ++i) {
        std::string existing, ignored;
        if (SplitKv(lines[i], existing, ignored) && existing == key) {
            lines[i] = stored;
            return;
        }
    }
    lines.insert(lines.begin() + end, stored);
}

struct ProfileKv {
    std::string key;
    std::string value;
};

std::vector<ProfileKv> SectionKeys(const std::vector<std::string>& lines, const char* section) {
    std::vector<ProfileKv> out;
    const int start = FindHeader(lines, section);
    if (start < 0) return out;
    const int end = NextHeader(lines, start);
    for (int i = start + 1; i < end; ++i) {
        ProfileKv kv;
        if (!SplitKv(lines[i], kv.key, kv.value) || FanKey(kv.key)) continue;
        out.push_back(std::move(kv));
    }
    return out;
}

std::string SignatureOf(const std::vector<ProfileKv>& keys) {
    std::string out;
    for (const auto& kv : keys) out += kv.key + "=" + kv.value + "\n";
    return out;
}

std::string ValueOf(const std::vector<ProfileKv>& keys, const char* name) {
    for (const auto& kv : keys)
        if (kv.key == name) return kv.value;
    return {};
}

void CopyOcSection(std::vector<std::string>& lines, const char* from, const char* to) {
    const auto keys = SectionKeys(lines, from);
    const int start = FindHeader(lines, to);
    if (start >= 0) {
        const int end = NextHeader(lines, start);
        for (int i = end - 1; i > start; --i) {
            std::string key, value;
            if (SplitKv(lines[i], key, value) && !FanKey(key)) lines.erase(lines.begin() + i);
        }
    }
    for (const auto& kv : keys) PutKey(lines, to, kv.key + "=" + kv.value);
}

const char* kOcSections[] = {"Profile1", "Profile2", "Profile3", "Profile4", "Profile5", "Startup"};

std::string PickChangedSection(const std::vector<std::string>& before, const std::vector<std::string>& after) {
    const auto defaults = SectionKeys(after, "Defaults");
    const std::string defaultSig = SignatureOf(defaults);
    std::string best;
    size_t bestScore = 0;
    for (const char* name : kOcSections) {
        const auto now = SectionKeys(after, name);
        const std::string nowSig = SignatureOf(now);
        if (nowSig.empty() || nowSig == SignatureOf(SectionKeys(before, name)) || nowSig == defaultSig) continue;
        const size_t score = ValueOf(now, "VFCurve").size() + nowSig.size();
        if (score > bestScore) {
            bestScore = score;
            best = name;
        }
    }
    return best;
}

int SignedNumber(const std::string& text) {
    size_t i = 0;
    int sign = 1;
    if (!text.empty() && text[0] == '-') {
        sign = -1;
        i = 1;
    }
    int value = 0;
    for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) value = value * 10 + (text[i] - '0');
    return sign * value;
}

std::wstring MhzText(int khz) {
    const int mhz = khz / 1000;
    if (mhz > 0) return L"+" + std::to_wstring(mhz);
    return std::to_wstring(mhz);
}

std::wstring ProfilesDir(const std::wstring& exe) {
    const size_t slash = exe.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    return exe.substr(0, slash) + L"\\Profiles";
}

std::wstring HardwareProfile(const std::wstring& exe, const std::string& gpuId) {
    const std::wstring dir = ProfilesDir(exe);
    if (dir.empty()) return {};
    if (!gpuId.empty()) {
        const std::wstring named = dir + L"\\" + std::wstring(gpuId.begin(), gpuId.end()) + L".cfg";
        if (GetFileAttributesW(named.c_str()) != INVALID_FILE_ATTRIBUTES) return named;
    }
    WIN32_FIND_DATAW fd{};
    const HANDLE find = FindFirstFileW((dir + L"\\VEN_10DE*.cfg").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    ULONGLONG bestTime = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const ULONGLONG stamp = (static_cast<ULONGLONG>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                fd.ftLastWriteTime.dwLowDateTime;
        if (stamp >= bestTime) {
            bestTime = stamp;
            best = dir + L"\\" + fd.cFileName;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return best;
}

// Writes the section the scanner changed into profile 1 and the startup section.
// Fan lines stay where they were. The caller then applies profile 1 immediately
// and again at every logon.
bool PersistScannedCurve(const std::wstring& exe, const std::string& gpuId, const std::string& beforeText,
                         const std::string& capturedText, std::wstring& detail) {
    const std::wstring path = HardwareProfile(exe, gpuId);
    if (path.empty()) return false;
    std::string after;
    if (!ReadFileText(path, after)) after = capturedText;
    const auto beforeLines = SplitLines(beforeText);
    auto lines = SplitLines(after);
    std::string source = PickChangedSection(beforeLines, lines);
    if (source.empty() && !capturedText.empty() && capturedText != after) {
        auto captured = SplitLines(capturedText);
        source = PickChangedSection(beforeLines, captured);
        if (!source.empty()) lines = std::move(captured);
    }
    if (source.empty()) return false;
    const std::string want = SignatureOf(SectionKeys(lines, source.c_str()));
    if (want.empty()) return false;
    CopyOcSection(lines, source.c_str(), "Profile1");
    CopyOcSection(lines, source.c_str(), "Startup");
    const bool crlf = beforeText.find("\r\n") != std::string::npos || after.find("\r\n") != std::string::npos;
    if (!WriteTextFile(path, JoinLines(lines, crlf))) return false;
    std::string check;
    if (!ReadFileText(path, check)) return false;
    const auto saved = SplitLines(check);
    if (SignatureOf(SectionKeys(saved, "Profile1")) != want) return false;
    if (SignatureOf(SectionKeys(saved, "Startup")) != want) return false;
    const auto profile = SectionKeys(saved, "Profile1");
    const int core = SignedNumber(ValueOf(profile, "CoreClkBoost"));
    const int memory = SignedNumber(ValueOf(profile, "MemClkBoost"));
    detail = L"Saved the scanned curve as profile 1 and as the current startup settings";
    if (core || memory) {
        detail += L" (core " + MhzText(core) + L" MHz, memory " + MhzText(memory) + L" MHz)";
    }
    detail += L". Profile 1 is applied now and at every logon.";
    return true;
}

std::vector<std::wstring> ProfileFiles(const std::wstring& exe) {
    std::vector<std::wstring> out;
    const std::wstring dir = ProfilesDir(exe);
    if (dir.empty()) return out;
    WIN32_FIND_DATAW fd{};
    const HANDLE find = FindFirstFileW((dir + L"\\*.cfg").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        out.push_back(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return out;
}

bool ClockKey(const std::string& key) {
    if (FanKey(key)) return false;
    if (key == "VFCurve" || key == "Curve" || key == "OCCurve" || key == "LockVoltagePoint") return true;
    if (key.find("Curve") != std::string::npos || key.compare(0, 2, "VF") == 0) return true;
    return key == "CoreClk" || key == "MemClk" || key == "CoreClkBoost" || key == "MemClkBoost" || key == "CoreVoltage" ||
           key == "CoreVoltageBoost" || key == "MemVoltage" || key == "MemVoltageBoost";
}

void StripClockLocks(std::vector<std::string>& lines, const char* section) {
    const int start = FindHeader(lines, section);
    if (start < 0) return;
    const int end = NextHeader(lines, start);
    for (int i = end - 1; i > start; --i) {
        std::string key, value;
        if (SplitKv(lines[i], key, value) && ClockKey(key)) lines.erase(lines.begin() + i);
    }
    // Boost of 0 is "no offset". An absolute CoreClk of 0 would be a locked frequency, so those
    // keys are removed above and not written back.
    const char* zeros[] = {"CoreClkBoost", "MemClkBoost", "CoreVoltageBoost", "MemVoltageBoost"};
    for (const char* name : zeros) PutKey(lines, section, std::string(name) + "=0");
}

std::vector<DWORD> PidsNamed(const wchar_t* exeName) {
    std::vector<DWORD> out;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) out.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

void CloseImage(const wchar_t* exeName) {
    for (DWORD pid : PidsNamed(exeName)) {
        EnumWindows(ClosePidWindow, static_cast<LPARAM>(pid));
        const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
        if (!process) continue;
        if (WaitForSingleObject(process, 8000) != WAIT_OBJECT_0) TerminateProcess(process, 0);
        CloseHandle(process);
    }
}

// Profile 1 keeps the scanned curve. Low power points the live Startup section at the
// card's own defaults and does not pass -profile1, so Afterburner is not what holds
// the clocks up. High performance copies profile 1 back and applies it.
std::wstring ApplyAfterburnerModeImpl(bool low) {
    const std::wstring ab = AfterburnerExe();
    if (ab.empty()) return {};
    const std::vector<std::wstring> files = ProfileFiles(ab);
    if (files.empty()) return {};
    bool haveCurve = false;
    bool wrote = false;
    for (const auto& path : files) {
        std::string text;
        if (!ReadFileText(path, text)) continue;
        auto lines = SplitLines(text);
        const bool profile = !SectionKeys(lines, "Profile1").empty();
        if (profile) haveCurve = true;
        if (low) {
            if (!SectionKeys(lines, "Defaults").empty()) CopyOcSection(lines, "Defaults", "Startup");
            StripClockLocks(lines, "Startup");
        } else if (profile) {
            CopyOcSection(lines, "Profile1", "Startup");
        } else {
            continue;
        }
        const bool crlf = text.find("\r\n") != std::string::npos;
        if (WriteTextFile(path, JoinLines(lines, crlf))) wrote = true;
    }
    if (!low && !haveCurve) return {};
    CloseImage(L"MSIAfterburner.exe");
    const wchar_t* args = (!low && haveCurve) ? L"-profile1" : L"";
    Started live = StartShown(ab, args);
    const bool started = live.ok;
    CloseStarted(live);
    std::wstring note;
    if (low) {
        note = L"Afterburner is not holding the scanned curve, so the card can drop to its idle clocks and voltage.";
        if (!started) note += L" Afterburner did not reopen; the curve is still lifted off the live settings.";
    } else if (haveCurve) {
        note = started ? L"Afterburner profile 1 is applied again."
                       : L"Profile 1 was restored for startup, but Afterburner did not reopen.";
    }
    if (!ScheduleInteractive(L"Synchronus Afterburner", ab, args) && !note.empty())
        note += L" The logon task could not be updated.";
    (void)wrote;
    return note;
}

}  // namespace

bool InstallAfterburner(Feed* feed, std::wstring& err) {
    auto stopped = [&] { return feed && feed->Cancelled(); };
    auto log = [&](const std::wstring& s) { if (feed) feed->Log(s); };
    auto phase = [&](const wchar_t* d) { if (feed) feed->Phase(L"AFTERBURNER", d); };
    if (stopped()) {
        err = L"Stopped.";
        return false;
    }
    phase(L"download and scan, about 30 minutes");
    log(L"The Afterburner download and OC scan take about 30 minutes.");

    std::wstring ab = AfterburnerExe();
    if (ab.empty()) {
        phase(L"downloading MSI Afterburner");
        log(L"Downloading MSI Afterburner 4.6.6 from the Guru3D archive.");
        std::wstring zipErr;
        const std::wstring seven = EnsureSevenZip(feed, zipErr);
        if (seven.empty()) {
            err = zipErr.empty() ? L"7-Zip is required to open the Afterburner package." : zipErr;
            return false;
        }
        const std::wstring dir = DriverDir();
        EnsureDir(dir);
        const std::wstring zip = dir + L"\\MSIAfterburnerSetup466.zip";
        DeleteFileW(zip.c_str());
        const HANDLE file = CreateFileW(zip.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            err = L"Could not store the Afterburner download.";
            return false;
        }
        std::atomic<bool> stop{false};
        Sha256 sha;
        HttpOut res;
        const wchar_t* url =
            L"https://ftp.nluug.nl/pub/games/PC/guru3d/afterburner/%5BGuru3D%5D-MSIAfterburnerSetup466Build16757.zip";
        const bool saved = Http(
            Allow::Afterburner, L"GET", url, true, 64ull << 20,
            [&](const BYTE* p, DWORD n, uint64_t got, uint64_t total) {
                if (stopped()) {
                    stop.store(true);
                    return false;
                }
                DWORD wrote = 0;
                if (!WriteFile(file, p, n, &wrote, nullptr) || wrote != n) return false;
                sha.Add(p, n);
                if (feed && total) feed->Progress(std::min(0.25, 0.25 * static_cast<double>(got) / static_cast<double>(total)), 0, 0);
                return true;
            },
            res, err, stop);
        CloseHandle(file);
        const std::wstring digest = sha.Hex();
        constexpr wchar_t kHash[] = L"348e9690a638d84e30e32e9c7c2dd7aad9fd82d71eced1942c04c4c5620b0e1e";
        if (!saved || !HexEq(digest, kHash)) {
            DeleteFileW(zip.c_str());
            if (stopped() || res.stopped) err = L"Stopped.";
            else if (!saved && err.empty()) err = L"The Afterburner download failed.";
            else err = L"The Afterburner download did not match the published checksum.";
            return false;
        }
        const std::wstring unpack = dir + L"\\afterburner-setup";
        RemoveTree(unpack);
        EnsureDir(unpack);
        log(L"Unpacking the Afterburner installer.");
        const std::wstring xcmd = L"\"" + seven + L"\" x -y -o\"" + unpack + L"\" \"" + zip + L"\"";
        const Proc unzip = RunProcess(seven, xcmd, dir, 5u * 60u * 1000u, true, true);
        const std::wstring setup = unpack + L"\\MSIAfterburnerSetup466.exe";
        if (!unzip.started || unzip.timedOut || unzip.code != 0 || !LooksLikePe(setup)) {
            RemoveTree(unpack);
            DeleteFileW(zip.c_str());
            err = L"The Afterburner package could not be unpacked.";
            return false;
        }
        phase(L"installing MSI Afterburner and RivaTuner");
        log(L"Installing MSI Afterburner.");
        std::wstring scmd = L"\"" + setup + L"\" /S";
        const std::wstring dest = AfterburnerInstallDir();
        if (!dest.empty()) {
            log(L"Afterburner folder: " + dest);
            scmd += L" /D=" + dest;
        }
        const Proc inst = RunProcess(setup, scmd, unpack, 10u * 60u * 1000u, true, true);
        if (!inst.started || inst.timedOut || inst.code != 0) {
            RemoveTree(unpack);
            DeleteFileW(zip.c_str());
            err = L"MSI Afterburner did not install (" + CodeText(inst.code) + L").";
            return false;
        }
        if (RtssExe().empty()) {
            log(L"Installing RivaTuner Statistics Server.");
            const std::wstring rtssSetup = unpack + L"\\RTSSSetup.exe";
            const std::wstring ecmd = L"\"" + seven + L"\" e \"" + setup + L"\" -o\"" + unpack + L"\" \"Redist\\RTSSSetup.exe\" -y";
            RunProcess(seven, ecmd, unpack, 2u * 60u * 1000u, true, true);
            if (LooksLikePe(rtssSetup)) {
                const std::wstring rcmd = L"\"" + rtssSetup + L"\" /S";
                RunProcess(rtssSetup, rcmd, unpack, 10u * 60u * 1000u, true, true);
            }
        }
        RemoveTree(unpack);
        DeleteFileW(zip.c_str());
        ab = AfterburnerExe();
        if (ab.empty()) {
            err = L"MSI Afterburner installed, but MSIAfterburner.exe was not found.";
            return false;
        }
        log(L"MSI Afterburner is installed.");
    } else {
        log(L"MSI Afterburner is already installed.");
    }

    ConfigureAfterburner(ab);
    const PciGpu pci = DiscretePciGpu();
    if (!pci.name.empty()) {
        log(L"PCI-E graphics card: " + pci.name);
        PreferHighPerformanceGpu(ab);
    } else {
        log(L"No PCI-E graphics card was found. Integrated graphics will not be scanned.");
    }
    const std::wstring rtss = RtssExe();
    if (!rtss.empty()) log(L"RivaTuner Statistics Server is installed.");
    else log(L"RivaTuner Statistics Server was not found next to Afterburner.");

    const bool nvidia = GetFileAttributesW(L"C:\\Windows\\System32\\nvapi64.dll") != INVALID_FILE_ATTRIBUTES;
    const size_t slash = ab.find_last_of(L"\\/");
    const std::wstring scanner = slash == std::wstring::npos
                                     ? L""
                                     : ab.substr(0, slash) + L"\\Bundle\\OCScanner\\MSIOCScanner_x64.exe";
    if (!scanner.empty()) PreferHighPerformanceGpu(scanner);
    bool scanned = false;
    bool profileReady = false;
    std::string scannedGpuId;
    std::string profileBeforeText;
    if (!pci.nvidia) {
        log(L"The OC scanner was not started. It runs on the PCI-E NVIDIA card, not integrated graphics.");
    } else if (!nvidia) {
        log(L"The OC scanner targets NVIDIA. Afterburner will still apply its saved settings at logon.");
    } else if (GetFileAttributesW(scanner.c_str()) == INVALID_FILE_ATTRIBUTES) {
        log(L"The OC scanner was not in this Afterburner install. Startup apply is still configured.");
    } else if (!stopped()) {
        phase(L"scanning a stable overclock");
        if (feed) {
            feed->Narrate(L"OC scanner",
                          L"The Afterburner download and this scan take about 30 minutes. The scan uses the PCI-E "
                          L"graphics card. Leave the scanner window open. The curve is applied to the current settings, saved as profile 1, and applied at every logon.");
        }
        log(L"Starting MSI Afterburner, then the OC scanner.");
        Started burner = StartShown(ab, L"");
        if (!burner.ok) {
            log(L"MSI Afterburner did not start, so the OC scanner did not run.");
        } else {
            std::wstring selectedGpu;
            int gpuPick = 0;
            for (int i = 0; i < 16 && !stopped(); ++i) {
                const HWND afterburner = FindAfterburnerWindow(burner.pid);
                std::wstring which;
                const int pick = SelectPciGpu(afterburner, pci.name, which);
                if (pick != 0) gpuPick = pick;
                if (pick == 1) {
                    selectedGpu = which;
                    break;
                }
                Sleep(500);
            }
            if (gpuPick < 0) {
                log(L"Afterburner only listed integrated graphics. The PCI-E card was not scanned.");
                EnumWindows(ClosePidWindow, static_cast<LPARAM>(burner.pid));
                WaitForSingleObject(burner.process, 5000);
                TerminateProcess(burner.process, 1);
                CloseStarted(burner);
            } else {
            if (!selectedGpu.empty()) log(L"Afterburner is set to " + selectedGpu + L".");
            else log(L"Windows is set to run Afterburner and the scanner on the PCI-E card.");
            Sleep(1200);
            {
                const std::wstring beforePath = HardwareProfile(ab, "");
                if (!beforePath.empty()) ReadFileText(beforePath, profileBeforeText);
            }
            Started scan = StartShown(scanner, L"");
            if (!scan.ok) {
                CloseStarted(burner);
                log(L"The OC scanner did not start. Afterburner will still apply its saved settings at logon.");
            } else {
                UiAuto uia;
                HWND dlg = nullptr;
                bool running = false;
                bool blockedIntegrated = false;
                bool scannerNoted = false;
                int presses = 0;
                ULONGLONG pressedAt = 0;
                const ULONGLONG ready0 = GetTickCount64();
                while (!stopped() && GetTickCount64() - ready0 < 30000) {
                    dlg = FindScannerWindow(scan.pid);
                    if (!dlg) {
                        Sleep(250);
                        continue;
                    }
                    std::wstring scannerGpu;
                    if (!scannerNoted) {
                        const int scannerPick = SelectPciGpu(dlg, pci.name, scannerGpu);
                        if (scannerPick < 0) {
                            blockedIntegrated = true;
                            log(L"The OC scanner is aimed at integrated graphics. The PCI-E card was not scanned.");
                            break;
                        }
                        if (scannerPick == 1) {
                            scannerNoted = true;
                            if (!scannerGpu.empty()) log(L"OC scanner target: " + scannerGpu + L".");
                        }
                    }
                    const std::wstring report = uia.Name(dlg, L"1007");
                    const std::wstring label = ButtonLabel(dlg, 1001);
                    if (label == L"Stop" || report.find(L"Scanning point") != std::wstring::npos ||
                        report.find(L"Start scanning") != std::wstring::npos ||
                        report.find(L"Resume scanning") != std::wstring::npos) {
                        running = true;
                        break;
                    }
                    const bool connected = report.find(L"Connected to MSI Afterburner") != std::wstring::npos ||
                                            (report.empty() && GetTickCount64() - ready0 > 4000);
                    const HWND btn = GetDlgItem(dlg, 1001);
                    const bool retry = presses > 0 && label == L"Scan" &&
                                        report.find(L"Failed to start scanning") != std::wstring::npos &&
                                        GetTickCount64() - pressedAt > 4000 && presses < 3;
                    if (btn && IsWindowEnabled(btn) && label == L"Scan" && connected && (presses == 0 || retry)) {
                        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(1001, BN_CLICKED), reinterpret_cast<LPARAM>(btn));
                        ++presses;
                        pressedAt = GetTickCount64();
                        log(L"Pressed Scan.");
                    }
                    Sleep(400);
                }
                if (blockedIntegrated) {
                    if (dlg && IsWindow(dlg)) PostMessageW(dlg, WM_CLOSE, 0, 0);
                    TerminateProcess(scan.process, 1);
                    CloseStarted(scan);
                    EnumWindows(ClosePidWindow, static_cast<LPARAM>(burner.pid));
                    WaitForSingleObject(burner.process, 5000);
                    TerminateProcess(burner.process, 1);
                    CloseStarted(burner);
                } else if (stopped()) {
                    TerminateProcess(scan.process, 1);
                    err = L"Stopped.";
                    CloseStarted(scan);
                    EnumWindows(ClosePidWindow, static_cast<LPARAM>(burner.pid));
                    WaitForSingleObject(burner.process, 5000);
                    TerminateProcess(burner.process, 1);
                    CloseStarted(burner);
                    return false;
                } else if (!running) {
                    log(L"The OC scanner opened, but the scan did not start. The window was left open.");
                    CloseStarted(scan);
                    CloseStarted(burner);
                } else {
                    log(L"The OC scan is running.");
                    const ULONGLONG t0 = GetTickCount64();
                    constexpr DWORD kScanMs = 45u * 60u * 1000u;
                    bool done = false;
                    bool failed = false;
                    while (!stopped()) {
                        const DWORD w = WaitForSingleObject(scan.process, 1000);
                        const DWORD elapsed = static_cast<DWORD>(GetTickCount64() - t0);
                        if (!dlg || !IsWindow(dlg)) dlg = FindScannerWindow(scan.pid);
                        const std::wstring report = dlg ? uia.Name(dlg, L"1007") : L"";
                        const std::wstring label = ButtonLabel(dlg, 1001);
                        double frac = std::min(1.0, static_cast<double>(elapsed) / (30.0 * 60.0 * 1000.0));
                        const double points = ScanPointFrac(report);
                        if (points >= 0) frac = std::min(1.0, points);
                        if (feed) feed->Progress(0.30 + 0.65 * frac, elapsed / 1000.0, 0);
                        const int outcome = ScanOutcome(report);
                        if (outcome == 1) {
                            const ULONGLONG exportWait = GetTickCount64();
                            while (!stopped() && report.find(L"Overclocked curve exported") == std::wstring::npos &&
                                   GetTickCount64() - exportWait < 15000) {
                                Sleep(500);
                                const std::wstring again = dlg ? uia.Name(dlg, L"1007") : report;
                                if (again.find(L"Overclocked curve exported") != std::wstring::npos ||
                                    ScanOutcome(again) < 0) {
                                    if (ScanOutcome(again) < 0) failed = true;
                                    break;
                                }
                            }
                            scanned = !failed;
                            done = true;
                            break;
                        }
                        if (outcome < 0 || (label == L"Scan" && elapsed > 8000 && outcome == 0 &&
                                            report.find(L"Start scanning") == std::wstring::npos &&
                                            report.find(L"Resume scanning") == std::wstring::npos &&
                                            report.find(L"Scanning point") == std::wstring::npos)) {
                            failed = true;
                            done = true;
                            break;
                        }
                        if (w == WAIT_OBJECT_0) {
                            done = true;
                            scanned = outcome > 0;
                            failed = outcome < 0;
                            break;
                        }
                        if (elapsed >= kScanMs) break;
                    }
                    if (stopped()) {
                        TerminateProcess(scan.process, 1);
                        err = L"Stopped.";
                        CloseStarted(scan);
                        EnumWindows(ClosePidWindow, static_cast<LPARAM>(burner.pid));
                        WaitForSingleObject(burner.process, 5000);
                        TerminateProcess(burner.process, 1);
                        CloseStarted(burner);
                        return false;
                    }
                    if (scanned) {
                        log(L"The OC scanner finished and sent the curve to Afterburner.");
                        const CurveApply applied = FlushScannedCurve(burner.pid, pci.dev);
                        scannedGpuId = applied.gpuId;
                        if (applied.flushed) log(L"Applied the scanned curve to the current settings.");
                        else log(L"Afterburner did not confirm the apply. The exported curve is still saved if it wrote its profile.");
                        std::string captured;
                        for (int attempt = 0; attempt < 20 && captured.empty() && !stopped(); ++attempt) {
                            const std::wstring path = HardwareProfile(ab, scannedGpuId);
                            std::string now;
                            if (!path.empty() && ReadFileText(path, now) &&
                                !PickChangedSection(SplitLines(profileBeforeText), SplitLines(now)).empty()) {
                                captured = std::move(now);
                                break;
                            }
                            Sleep(500);
                        }
                        if (dlg && IsWindow(dlg)) PostMessageW(dlg, WM_CLOSE, 0, 0);
                        if (WaitForSingleObject(scan.process, 15000) != WAIT_OBJECT_0) TerminateProcess(scan.process, 0);
                        CloseStarted(scan);
                        EnumWindows(ClosePidWindow, static_cast<LPARAM>(burner.pid));
                        if (WaitForSingleObject(burner.process, 15000) != WAIT_OBJECT_0) TerminateProcess(burner.process, 0);
                        CloseStarted(burner);
                        std::wstring profileDetail;
                        for (int attempt = 0; attempt < 10 && !profileReady; ++attempt) {
                            profileReady = PersistScannedCurve(ab, scannedGpuId, profileBeforeText, captured, profileDetail);
                            if (!profileReady) Sleep(400);
                        }
                        if (profileReady) log(profileDetail);
                        else log(L"The scanned curve was applied, but it was not saved into a profile.");
                    } else if (!done) {
                        log(L"The OC scanner is still running after 45 minutes. It was left open.");
                        CloseStarted(scan);
                        CloseStarted(burner);
                    } else {
                        log(L"The OC scanner finished without a new curve. Afterburner will still apply its saved settings at logon.");
                        if (dlg && IsWindow(dlg)) PostMessageW(dlg, WM_CLOSE, 0, 0);
                        if (WaitForSingleObject(scan.process, 15000) != WAIT_OBJECT_0) TerminateProcess(scan.process, 0);
                        CloseStarted(scan);
                        EnumWindows(ClosePidWindow, static_cast<LPARAM>(burner.pid));
                        if (WaitForSingleObject(burner.process, 15000) != WAIT_OBJECT_0) TerminateProcess(burner.process, 0);
                        CloseStarted(burner);
                    }
                }
            }
            }
        }
    }

    if (scanned && !profileReady) {
        err = L"The scan applied the curve, but it was not saved for the next startup.";
        return false;
    }
    ConfigureAfterburner(ab);
    DeleteLogonTask(L"MSIAfterburner");
    if (gui::LowPower()) {
        const std::wstring note = ApplyAfterburnerModeImpl(true);
        log(note.empty() ? L"Low power is selected. The scanned curve stays in profile 1 and is not applied." : note);
    } else if (profileReady) {
        Started live = StartShown(ab, L"-profile1");
        if (live.ok) {
            log(L"Applied profile 1 to the current settings.");
            CloseStarted(live);
        } else {
            log(L"Profile 1 was saved, but Afterburner did not reopen to apply it.");
        }
        if (!ScheduleInteractive(L"Synchronus Afterburner", ab, L"-profile1")) {
            err = L"Profile 1 was saved, but Afterburner could not be set to apply it at logon.";
            return false;
        }
        log(L"Afterburner will start at each logon and apply profile 1.");
    } else if (!ScheduleInteractive(L"Synchronus Afterburner", ab, L"")) {
        log(L"Could not create the Afterburner logon task.");
    } else {
        log(L"Afterburner will start at each logon.");
    }
    if (!rtss.empty()) {
        if (ScheduleInteractive(L"Synchronus RivaTuner", rtss, L"")) log(L"RivaTuner will start at each logon.");
        else log(L"Could not create the RivaTuner logon task.");
    }
    if (feed) feed->Progress(1, 0, 0);
    err.clear();
    return true;
}

void RemoveAfterburnerStartup() {
    DeleteLogonTask(L"Synchronus Afterburner");
    DeleteLogonTask(L"Synchronus RivaTuner");
}

std::wstring ApplyAfterburnerPowerMode(bool lowPower) { return ApplyAfterburnerModeImpl(lowPower); }

}  // namespace gui
