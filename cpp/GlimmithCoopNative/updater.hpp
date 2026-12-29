#pragma once
// In-game updates: asks GitHub for the latest release, downloads its zip and puts the files from
// its mod\ folder next to the game exe. Windows won't let a loaded DLL be overwritten, but it can
// be renamed, so a changed file that is in use is moved aside as <name>.gcoop-old and the new one
// copied in its place; the new files load on the next start, which deletes the .gcoop-old ones.
// Everything slow runs on a worker thread; the game thread polls state().
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace gcoop::update
{
    namespace fs = std::filesystem;

    constexpr const wchar_t* kLatestUrl = L"https://api.github.com/repos/tyler-marr/GlimmithCoop/releases/latest";
    constexpr const wchar_t* kOldSuffix = L".gcoop-old";

    enum class State { Idle, Checking, UpToDate, Available, Downloading, Installed, Failed };

    // -1 / 0 / 1. Numeric parts compared in order; anything after the numbers ("0.9-test") is ignored.
    inline int compare_versions(const std::string& a, const std::string& b)
    {
        auto parts = [](const std::string& s) {
            std::vector<int> v;
            size_t i = 0;
            while (i < s.size() && isdigit(static_cast<unsigned char>(s[i])))
            {
                int n = 0;
                while (i < s.size() && isdigit(static_cast<unsigned char>(s[i]))) n = n * 10 + (s[i++] - '0');
                v.push_back(n);
                if (i < s.size() && s[i] == '.') ++i;
                else break;
            }
            return v;
        };
        auto pa = parts(a), pb = parts(b);
        for (size_t i = 0; i < std::max(pa.size(), pb.size()); ++i)
        {
            const int x = i < pa.size() ? pa[i] : 0, y = i < pb.size() ? pb[i] : 0;
            if (x != y) return x < y ? -1 : 1;
        }
        return 0;
    }

    // GET over WinHTTP (follows GitHub's redirect to its download host). Empty error = success.
    inline std::string http_get(const std::wstring& url, std::string& body, size_t max_bytes = 64u << 20)
    {
        body.clear();
        URL_COMPONENTS uc{sizeof(uc)};
        wchar_t host[256]{}, path[2048]{};
        uc.lpszHostName = host;
        uc.dwHostNameLength = 256;
        uc.lpszUrlPath = path;
        uc.dwUrlPathLength = 2048;
        wchar_t extra[2048]{};
        uc.lpszExtraInfo = extra;
        uc.dwExtraInfoLength = 2048;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return "bad url";
        const std::wstring object = std::wstring(path) + extra;
        struct H
        {
            HINTERNET h{};
            ~H() { if (h) WinHttpCloseHandle(h); }
        } session, connect, request;
        session.h = WinHttpOpen(L"GlimmithCoop-updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session.h) return "no internet (WinHttpOpen " + std::to_string(GetLastError()) + ")";
        WinHttpSetTimeouts(session.h, 10000, 10000, 15000, 30000);
        connect.h = WinHttpConnect(session.h, host, uc.nPort, 0);
        if (!connect.h) return "can't connect (" + std::to_string(GetLastError()) + ")";
        const DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
        request.h = WinHttpOpenRequest(connect.h, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!request.h) return "can't open request (" + std::to_string(GetLastError()) + ")";
        const wchar_t* headers = L"Accept: application/vnd.github+json, application/octet-stream\r\n";
        if (!WinHttpSendRequest(request.h, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request.h, nullptr))
            return "no answer from " + std::string(host, host + wcslen(host)) + " (" + std::to_string(GetLastError()) + ")";
        DWORD status = 0, len = sizeof(status);
        WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &len,
                            WINHTTP_NO_HEADER_INDEX);
        for (;;)
        {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(request.h, &avail)) return "download interrupted (" + std::to_string(GetLastError()) + ")";
            if (avail == 0) break;
            const size_t at = body.size();
            if (at + avail > max_bytes) return "download too large";
            body.resize(at + avail);
            DWORD got = 0;
            if (!WinHttpReadData(request.h, body.data() + at, avail, &got)) return "download interrupted (" + std::to_string(GetLastError()) + ")";
            body.resize(at + got);
        }
        if (status != 200) return "HTTP " + std::to_string(status);
        return {};
    }

    // First "key": "string value" after position `from` (enough for GitHub's release JSON).
    inline std::string json_string_after(const std::string& j, const std::string& key, size_t from = 0, size_t* at = nullptr)
    {
        const std::string k = "\"" + key + "\"";
        size_t p = j.find(k, from);
        if (p == std::string::npos) return {};
        p = j.find(':', p + k.size());
        if (p == std::string::npos) return {};
        p = j.find_first_not_of(" \t\r\n", p + 1);
        if (p == std::string::npos || j[p] != '"') return {};
        std::string out;
        for (++p; p < j.size() && j[p] != '"'; ++p)
        {
            if (j[p] == '\\' && p + 1 < j.size()) ++p;
            out += j[p];
        }
        if (at) *at = p;
        return out;
    }

    inline std::string sha256_hex(const std::string& data)
    {
        BCRYPT_ALG_HANDLE alg{};
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
        unsigned char digest[32]{};
        const bool ok = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()),
                                   digest, sizeof(digest)) == 0;
        BCryptCloseAlgorithmProvider(alg, 0);
        if (!ok) return {};
        static const char* hex = "0123456789abcdef";
        std::string out;
        for (unsigned char c : digest) out += {hex[c >> 4], hex[c & 15]};
        return out;
    }

    inline fs::path game_bin_dir() // Geri\Binaries\Win64
    {
        wchar_t buf[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
        return fs::path(buf).parent_path();
    }

    inline bool same_file(const fs::path& a, const fs::path& b)
    {
        std::error_code ec;
        if (fs::file_size(a, ec) != fs::file_size(b, ec) || ec) return false;
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        std::string x((std::istreambuf_iterator<char>(fa)), {}), y((std::istreambuf_iterator<char>(fb)), {});
        return x == y;
    }

    // Deletes files left over from the last update (they were in use then; they aren't now).
    inline int remove_leftovers(const fs::path& bin = game_bin_dir())
    {
        int n = 0;
        std::error_code ec;
        auto sweep = [&](const fs::path& p) {
            if (p.native().ends_with(kOldSuffix) && fs::remove(p, ec)) ++n;
        };
        sweep(bin / (std::wstring(L"dwmapi.dll") + kOldSuffix));
        for (auto it = fs::recursive_directory_iterator(bin / L"ue4ss", fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            if (it->is_regular_file(ec)) sweep(it->path());
        return n;
    }

    class Updater
    {
      public:
        struct Shared
        {
            std::mutex m;
            std::atomic<State> state{State::Idle};
            std::string latest;      // newest release version, e.g. "0.9.2"
            std::string zip_url;
            std::string zip_sha256;  // from GitHub's asset digest, when it gives one
            std::string error;
            std::string log;         // what the last install did
            std::wstring latest_url{kLatestUrl};
            uint64_t checked_ms{0};
        };

        explicit Updater(std::string current) : m_current(std::move(current)) {}

        State state() const { return m_s->state.load(); }
        std::string latest() const { std::lock_guard l(m_s->m); return m_s->latest; }
        std::string error() const { std::lock_guard l(m_s->m); return m_s->error; }
        std::string log() const { std::lock_guard l(m_s->m); return m_s->log; }
        uint64_t checked_ms() const { std::lock_guard l(m_s->m); return m_s->checked_ms; }
        const std::string& current() const { return m_current; }
        void set_source(const std::wstring& url) { std::lock_guard l(m_s->m); m_s->latest_url = url; }
        bool busy() const { auto s = state(); return s == State::Checking || s == State::Downloading; }

        // Asks GitHub for the latest release. Ignored while busy or once an update is installed.
        void start_check()
        {
            const State s = state();
            if (busy() || s == State::Installed) return;
            m_s->state = State::Checking;
            std::thread([s = m_s, current = m_current] {
                std::wstring url;
                { std::lock_guard l(s->m); url = s->latest_url; }
                std::string body;
                std::string err = http_get(url, body, 4u << 20);
                std::string tag, zip, sha;
                if (err.empty())
                {
                    tag = json_string_after(body, "tag_name");
                    // The asset whose download URL ends in .zip. GitHub lists an asset's "digest"
                    // before its "browser_download_url", so look back for it (not past the previous asset).
                    const std::string key = "\"browser_download_url\"";
                    size_t prev = std::string::npos;
                    for (size_t kpos = body.find(key); kpos != std::string::npos; prev = kpos, kpos = body.find(key, kpos + 1))
                    {
                        std::string u = json_string_after(body, "browser_download_url", kpos);
                        if (!(u.size() > 4 && u.compare(u.size() - 4, 4, ".zip") == 0 && u.find("Setup") == std::string::npos)) continue;
                        zip = u;
                        const size_t dpos = body.rfind("\"digest\"", kpos);
                        if (dpos != std::string::npos && (prev == std::string::npos || dpos > prev))
                        {
                            std::string d = json_string_after(body, "digest", dpos);
                            if (d.rfind("sha256:", 0) == 0) sha = d.substr(7);
                        }
                        break;
                    }
                    if (tag.empty() || zip.empty()) err = "the latest release has no zip";
                }
                std::lock_guard l(s->m);
                s->checked_ms = GetTickCount64();
                if (!err.empty())
                {
                    s->error = err;
                    s->state = State::Failed;
                    return;
                }
                s->latest = (tag.size() > 1 && (tag[0] == 'v' || tag[0] == 'V')) ? tag.substr(1) : tag;
                s->zip_url = zip;
                s->zip_sha256 = sha;
                s->error.clear();
                s->state = compare_versions(s->latest, current) > 0 ? State::Available : State::UpToDate;
            }).detach();
        }

        // Downloads and installs the release found by start_check(). Only from Available (or a failed install).
        void install()
        {
            std::string zip_url;
            { std::lock_guard l(m_s->m); zip_url = m_s->zip_url; }
            if (busy() || zip_url.empty() || state() == State::Installed) return;
            m_s->state = State::Downloading;
            std::thread([s = m_s] { run_install(*s); }).detach();
        }

      private:
        static void fail(Shared& s, const std::string& why)
        {
            std::lock_guard l(s.m);
            s.error = why;
            s.state = State::Failed;
        }

        static void run_install(Shared& s)
        {
            std::string url, want_sha, version;
            {
                std::lock_guard l(s.m);
                url = s.zip_url;
                want_sha = s.zip_sha256;
                version = s.latest;
            }
            std::string zip;
            if (auto err = http_get(std::wstring(url.begin(), url.end()), zip); !err.empty()) return fail(s, "download failed: " + err);
            if (!want_sha.empty() && _stricmp(sha256_hex(zip).c_str(), want_sha.c_str()) != 0)
                return fail(s, "download was damaged (SHA-256 didn't match); try again");

            wchar_t tmp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp);
            const fs::path work = fs::path(tmp) / L"GlimmithCoop-update";
            std::error_code ec;
            fs::remove_all(work, ec);
            fs::create_directories(work / L"x", ec);
            const fs::path zip_path = work / L"release.zip";
            {
                std::ofstream f(zip_path, std::ios::binary);
                f.write(zip.data(), static_cast<std::streamsize>(zip.size()));
                if (!f) return fail(s, "couldn't save the download to " + zip_path.string());
            }

            // Windows 10+ ships bsdtar, which reads zips.
            wchar_t sysdir[MAX_PATH]{};
            GetSystemDirectoryW(sysdir, MAX_PATH);
            std::wstring cmd = L"\"" + (fs::path(sysdir) / L"tar.exe").wstring() + L"\" -xf \"" + zip_path.wstring() + L"\" -C \"" +
                               (work / L"x").wstring() + L"\"";
            STARTUPINFOW si{sizeof(si)};
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                return fail(s, "couldn't unpack the update (tar " + std::to_string(GetLastError()) + ")");
            WaitForSingleObject(pi.hProcess, 120000);
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            const fs::path src = work / L"x" / L"mod";
            if (code != 0 || !fs::exists(src / L"ue4ss" / L"Mods" / L"GlimmithCoopNative" / L"dlls" / L"main.dll"))
                return fail(s, "the update zip didn't unpack as expected");

            const fs::path bin = game_bin_dir();
            std::string log;
            int changed = 0;
            // Copy each changed file. Players' own UE4SS settings are kept.
            for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            {
                if (!it->is_regular_file()) continue;
                const fs::path rel = fs::relative(it->path(), src);
                if (rel == fs::path(L"ue4ss") / L"UE4SS-settings.ini") continue;
                const fs::path dst = bin / rel;
                if (fs::exists(dst) && same_file(it->path(), dst)) continue;
                fs::create_directories(dst.parent_path(), ec);
                fs::path old;
                if (fs::exists(dst))
                {
                    old = dst;
                    old += kOldSuffix;
                    if (!MoveFileExW(dst.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING))
                        return fail(s, "couldn't replace " + rel.string() + " (" + std::to_string(GetLastError()) +
                                           "). Quit the game and install the zip from GitHub by hand instead.");
                }
                if (!CopyFileW(it->path().c_str(), dst.c_str(), FALSE))
                {
                    const DWORD e = GetLastError();
                    if (!old.empty()) MoveFileExW(old.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
                    return fail(s, "couldn't write " + rel.string() + " (" + std::to_string(e) + "). Quit the game and install the zip from GitHub by hand instead.");
                }
                // Not in use (a script, say)? Then the old copy can go now.
                if (!old.empty()) DeleteFileW(old.c_str());
                log += rel.string() + "; ";
                ++changed;
            }
            fs::remove_all(work, ec);
            std::lock_guard l(s.m);
            s.log = std::to_string(changed) + " file(s) updated to " + version + ": " + log;
            s.error.clear();
            s.state = State::Installed;
        }

        std::string m_current;
        std::shared_ptr<Shared> m_s{std::make_shared<Shared>()};
    };
} // namespace gcoop::update
