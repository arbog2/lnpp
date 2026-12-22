#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
// The TCP_TABLE_CLASS enum lives here; iphlpapi.h only forward-declares its use
// in prototypes. The SDK dropped the old TCP_TABLE_OWNER_PID name in favour of
// the _LISTENER / _CONNECTIONS / _ALL variants.
#include <Iprtrmib.h>
#include "manager.h"
#include "downloader.h"
#include <tlhelp32.h>
#include <set>

// ============================ Path helpers ============================

const wchar_t* compName(Comp c) {
    switch (c) {
        case Comp::Nginx: return L"nginx";
        case Comp::Postgresql: return L"postgresql";
        case Comp::Redis: return L"redis";
        case Comp::Nodejs: return L"nodejs";
        case Comp::Php: return L"php";
        case Comp::Mysql: return L"mysql";
        default: return L"";
    }
}

const wchar_t* compDisplay(Comp c) {
    switch (c) {
        case Comp::Nginx: return L"nginx";
        case Comp::Postgresql: return L"PostgreSQL";
        case Comp::Redis: return L"Redis";
        case Comp::Nodejs: return L"Node.js";
        case Comp::Php: return L"PHP";
        case Comp::Mysql: return L"MySQL";
        default: return L"";
    }
}

std::wstring compBinDir(Comp c)       { return binCompDir(compName(c)); }
std::wstring compEtcDir(Comp c)       { return etcCompDir(compName(c)); }
std::wstring compDataDir(Comp c)      { return dataCompDir(compName(c)); }
std::wstring compDataVerDir(Comp c, const std::wstring& ver) {
    return dataCompVerDir(compName(c), ver);
}

// The directory the "配置" button opens. Under the etc=templates / data=runtime
// split, the live hand-editable configuration is always under data\, so opening
// etc\ would show template files that are never read at runtime — and for
// Node.js it showed a directory that does not exist at all.
std::wstring compConfigDir(Comp c) {
    // The version actually in use, or the component root when there is none.
    auto liveVerDir = [&](Comp comp) {
        std::wstring ver = iniGet(std::wstring(L"ver.") + compName(comp), L"");
        if (!ver.empty() && compVersionUsable(comp, ver)) return compDataVerDir(comp, ver);
        return compDataDir(comp);
    };
    switch (c) {
        // Site configs are the one thing hand-written per site. They are the
        // source of truth — do not point at the generated per-version copies
        // under data\nginx\<ver>\conf\vhosts, which are overwritten on start.
        case Comp::Nginx:      return nginxVhostSourceDir();
        case Comp::Postgresql: return liveVerDir(Comp::Postgresql);
        case Comp::Redis:      return liveVerDir(Comp::Redis);
        case Comp::Nodejs:     return compDataDir(Comp::Nodejs);
        // The generated php.ini lives next to the instance it belongs to, so
        // the "配置" button opens the ini the running php-cgi was started with.
        case Comp::Php:        return liveVerDir(Comp::Php);
        // data\mysql\<版本>\ (the generated my.ini plus conf.d\); the real
        // datadir is one level down under data\ so that --initialize-insecure
        // still sees an empty directory with the ini sitting next to it.
        case Comp::Mysql:      return liveVerDir(Comp::Mysql);
        default:               return compDataDir(c);
    }
}
std::wstring compBinDirVer(Comp c, const std::wstring& ver) {
    return joinPath(compBinDir(c), ver);
}

// Forward declarations: the SQL / command-line validators are defined in the
// postgresql section, but the version-switch migration code above it also
// builds a psql command line and needs them first.
static bool pgValidIdent(const std::wstring& s);
// The mysql section lives further down, but the shared lifecycle dispatchers
// (compStart / compStop) need these helpers before it.
static std::wstring myQuoteClientArg(const std::wstring& value);
static bool myCredsFile(std::wstring& path, std::wstring& err,
                        const std::wstring* pwdOverride = nullptr);
// Read-only kernel TCP-table probe, defined with the php section. Safe to call
// from any thread; used here to tell "our server is up" from "a foreign server
// holds the port". Declared in the same anonymous namespace as its definition.
namespace { bool tcpPortListening(const std::wstring& port); }
// phpStart() checks pool ownership before declaring a version already up, and
// the enumerator itself is defined further down next to phpStop.
static std::vector<DWORD> ourPhpCgiPids(const std::wstring& ver);
// Port whitelist shared by every command line and config value we build
// (psql / pg_dumpall / redis-cli / the nginx listen directive).
static bool validPort(const std::wstring& s);
// The php section lives near the end of this file, but the shared lifecycle
// dispatchers (compIsRunning / compStart / compStop) need it first.
static bool phpAnyRunning();

// ============================ Operation locks ============================
// The message returned when an operation is refused because another thread is
// already driving the same component. Exposed as a predicate so callers can tell
// "someone else is already on it" — benign, and in the Node.js path the expected
// outcome — apart from a genuine failure, instead of reading the same string two
// different ways in two different places.
static const wchar_t* kCompBusyMsg = L"该组件正在执行其他操作，请稍候";

bool compIsBusy(const std::wstring& err) { return err == kCompBusyMsg; }

// One lock per component. autoStartComponents() fires compStart for every
// component from its own thread, and compStart(Nodejs) additionally
// starts Redis as a side effect — so the same component really can be driven
// by two threads at once (two servers fighting over one port / data dir, or
// two config generators racing). try_lock makes the loser fail fast with a
// readable reason instead of corrupting state; recursive because
// compSwitchVersion holds the lock while calling compStop/compStart.
static std::recursive_mutex g_compOpMtx[(int)Comp::Count];

// Serialises config generation. Each gen*() function rewrites a file that other
// threads read (nginx -t, redis-server, postgres) and can append to
// postgresql.conf, so two overlapping runs are never what we want.
static std::mutex g_genCfgMtx;

// ============================ Runtime layout ============================
// The layout rule: etc\ carries templates only, data\ carries everything the
// program actually runs on. Called once from WinMain before any window exists.

// v1.5.3 moved the per-site vhost files out of etc\ (which now holds templates
// only) into data\. Migrate an existing set across so nobody silently loses
// their sites after upgrading.
static int migrateVhostSourceToData() {
    std::wstring from = joinPath(compEtcDir(Comp::Nginx), L"vhosts");
    std::wstring to = nginxVhostSourceDir();
    std::vector<std::wstring> stale;
    for (auto& f : listFiles(from, L"conf")) {
        if (f.rfind(L"_template", 0) == 0) continue;   // templates belong in etc
        stale.push_back(f);
    }
    if (stale.empty()) return 0;
    if (!makeDirs(to)) {
        logMsg(L"init", L"无法创建站点配置目录: " + to);
        return 0;
    }
    int moved = 0;
    for (auto& f : stale) {
        std::wstring src = joinPath(from, f);
        std::wstring dst = joinPath(to, f);
        if (fileExists(dst)) continue;                 // never clobber
        if (!copyFileW2(src, dst)) {
            logMsg(L"init", L"迁移站点配置失败（已保留原文件）: " + src);
            continue;
        }
        // Only remove the original once the copy is confirmed byte-for-byte
        // readable, so etc\ ends up holding templates only as promised.
        if (readFileText(dst).empty() && !readFileText(src).empty()) {
            logMsg(L"init", L"站点配置复制后校验失败（已保留原文件）: " + src);
            continue;
        }
        DeleteFileW(src.c_str());
        ++moved;
    }
    return moved;
}

void prepareRuntimeLayout() {
    // data\ is created if missing - everything the program runs on lives there.
    if (!makeDirs(dataDir())) {
        logMsg(L"init", L"无法创建数据目录: " + dataDir());
    }
    // Download list: data\packages.conf seeded from etc\packages.conf.tpl.
    prepareDownloadList();
    // Site configs: move etc\nginx\vhosts\*.conf into data\nginx\vhosts\.
    if (!makeDirs(nginxVhostSourceDir()))
        logMsg(L"init", L"无法创建站点配置目录: " + nginxVhostSourceDir());
    int moved = migrateVhostSourceToData();
    if (moved > 0) {
        logMsg(L"init", L"已把 " + std::to_wstring(moved) + L" 个站点配置从 etc\\nginx\\vhosts 迁移到 " +
                         nginxVhostSourceDir());
    }
}

// ============================ Component discovery ============================

// Natural (version-aware) descending comparison: "1.30" > "1.9", "2.0" > "1.99".
// Public so unit tests can verify the sort order without touching disk.
bool naturalGt(const std::wstring& a, const std::wstring& b) {
    auto parts = [](const std::wstring& value) {
        std::vector<unsigned long long> result;
        size_t i = 0;
        while (i < value.size()) {
            while (i < value.size() && !iswdigit(value[i])) ++i;
            if (i == value.size()) break;
            unsigned long long n = 0;
            while (i < value.size() && iswdigit(value[i])) {
                n = n * 10 + (value[i] - L'0');
                ++i;
            }
            result.push_back(n);
        }
        return result;
    };
    auto pa = parts(a), pb = parts(b);
    size_t n = pa.size() > pb.size() ? pa.size() : pb.size();
    for (size_t i = 0; i < n; ++i) {
        auto va = i < pa.size() ? pa[i] : 0;
        auto vb = i < pb.size() ? pb[i] : 0;
        if (va != vb) return va > vb;
    }
    return lowerStr(a) > lowerStr(b);
}

std::vector<std::wstring> compVersions(Comp c) {
    std::vector<std::wstring> versions;
    for (const auto& ver : listSubDirs(compBinDir(c))) {
        if (compVersionUsable(c, ver)) versions.push_back(ver);
    }
    std::sort(versions.begin(), versions.end(), naturalGt);
    return versions;
}

bool compFilesUsable(Comp c, const std::wstring& root, std::wstring* missing) {
    if (missing) missing->clear();
    if (!dirExists(root)) {
        if (missing) *missing = L"(组件目录)";
        return false;
    }
    std::vector<std::wstring> required;
    switch (c) {
        case Comp::Nginx:
            required.push_back(L"nginx.exe");
            break;
        case Comp::Postgresql:
            // initdb/postgres locate share\ relative to the executable. Without
            // these seed files initdb fails with "postgres.bki does not exist",
            // even though pg_ctl.exe alone used to make the version look usable.
            required = {
                L"bin\\pg_ctl.exe",
                L"bin\\initdb.exe",
                L"bin\\postgres.exe",
                L"share\\postgres.bki",
                L"share\\postgresql.conf.sample",
                L"share\\pg_hba.conf.sample",
                L"share\\information_schema.sql",
                L"share\\system_constraints.sql",
                L"share\\system_functions.sql",
                L"share\\system_views.sql",
                L"share\\snowball_create.sql",
                L"share\\timezone\\UTC",
                L"share\\tsearch_data\\english.stop",
                L"share\\extension\\plpgsql.control",
            };
            break;
        case Comp::Redis:
            required.push_back(L"redis-server.exe");
            break;
        case Comp::Nodejs:
            required.push_back(L"node.exe");
            break;
        case Comp::Php:
            required.push_back(L"php-cgi.exe");
            break;
        case Comp::Mysql:
            // The official zip ships bin\mysqld.exe (not a flat mysqld.exe in
            // the version root), so a copied-over tree without bin\ is not an
            // install at all.
            required.push_back(L"bin\\mysqld.exe");
            break;
        default:
            return false;
    }
    bool ok = true;
    for (const auto& rel : required) {
        if (!fileExists(joinPath(root, rel))) {
            ok = false;
            if (missing) {
                if (!missing->empty()) *missing += L"、";
                *missing += rel;
            }
        }
    }
    return ok;
}

bool compVersionUsable(Comp c, const std::wstring& ver) {
    if (ver.empty()) return false;
    return compFilesUsable(c, compBinDirVer(c, ver));
}

ComponentStatus compStatusImpl(Comp c, bool quick) {
    ComponentStatus st;
    st.versions = compVersions(c);
    st.installed = !st.versions.empty();
    if (st.installed) {
        // Current version persisted in ini
        std::wstring key = std::wstring(L"ver.") + compName(c);
        st.currentVersion = iniGet(key, L"");
        if (st.currentVersion.empty() || !compVersionUsable(c, st.currentVersion)) {
            st.currentVersion = st.versions.front();
            iniSet(key, st.currentVersion);
        }
    }
    st.running = quick ? compRunningQuick(c) : compIsRunning(c);
    return st;
}

ComponentStatus compStatus(Comp c) { return compStatusImpl(c, false); }

// Same as compStatus but never spawns a helper process (used by background
// polling so the UI thread never blocks on redis-cli / pm2 process launches).
ComponentStatus compStatusQuick(Comp c) { return compStatusImpl(c, true); }

// ============================ Process helpers ============================

std::wstring compExe(Comp c, const std::wstring& ver, const std::wstring& exeName) {
    // Node/nginx/redis have exe at version root; postgresql and mysql have bin/
    if (c == Comp::Postgresql || c == Comp::Mysql)
        return joinPath(joinPath(compBinDirVer(c, ver), L"bin"), exeName);
    return joinPath(compBinDirVer(c, ver), exeName);
}

static bool findExe(Comp c, const std::wstring& ver, const std::wstring& exeName, std::wstring& out) {
    out = compExe(c, ver, exeName);
    return fileExists(out);
}

// ---- nginx ----
static std::wstring nginxPidFile(const std::wstring& ver) {
    return joinPath(joinPath(compDataVerDir(Comp::Nginx, ver), L"logs"), L"nginx.pid");
}

static DWORD readPid(const std::wstring& file) {
    std::wstring s = trimStr(readFileText(file));
    if (s.empty()) return 0;
    try { return (DWORD)_wtoi(s.c_str()); } catch (...) { return 0; }
}

// True only when `pid`'s executable image is exactly exePath. Checking the
// image before trusting a pidfile prevents a stale PID (reused by an
// unrelated process) from making the manager refuse to start, or worse from
// making Stop terminate the wrong process.
static bool processImageIs(DWORD pid, const std::wstring& exePath) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD size = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &size);
    CloseHandle(h);
    if (!ok) return false;
    return lowerStr(toForward(path)) == lowerStr(toForward(exePath));
}

// True when `childDir` is `parentDir` itself or a directory beneath it. Both
// are compared case-insensitively with forward slashes. The separator check on
// the last matched character is what keeps e.g. bin\nginx\1.30x from matching
// version 1.30.
//
// Extracted because both nginx and php need it, and they had drifted: the php
// copy only handled the "subdirectory" case and forgot the exact match, so a
// php-cgi.exe sitting directly in bin\php\<ver>\ (which is where the flat
// Windows zip puts it) was never recognised as ours — Stop killed nothing and
// then blamed the port on a foreign process. Public so a unit test can pin the
// exact-match case that broke.
bool dirIsUnder(const std::wstring& childDir, const std::wstring& parentDir) {
    std::wstring e = lowerStr(toForward(childDir));
    std::wstring o = lowerStr(toForward(parentDir));
    if (o.empty()) return false;
    // strip a trailing separator so "bin\php\8.4.26\" also matches exactly
    while (o.size() > 1 && (o.back() == L'/' || o.back() == L'\\')) o.pop_back();
    if (e.size() < o.size()) return false;
    if (e == o) return true;
    return e.compare(0, o.size(), o) == 0 && (e[o.size()] == L'/' || e[o.size()] == L'\\');
}

// True when `pid` is an nginx.exe whose image lives under our own
// bin\nginx\<ver> directory. Matching by process name alone (the old code)
// made the manager "adopt" any nginx.exe on the system — its master pid then
// got written into our pidfile, and Stop/Reload would TerminateProcess a
// server we don't own.
static bool isOurNginx(DWORD pid, const std::wstring& ver) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD size = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &size);
    CloseHandle(h);
    if (!ok) return false;
    return dirIsUnder(dirOf(path), compBinDirVer(Comp::Nginx, ver));
}

static bool anyNginxRunning(const std::wstring& ver) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"nginx.exe") == 0 && isOurNginx(pe.th32ProcessID, ver)) {
                found = true; break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// nginx master = an nginx.exe process we own whose parent is not another
// nginx.exe (workers are children of the master; only the master answers
// -s quit / -s reload).
static DWORD nginxMasterPid(const std::wstring& ver) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    std::vector<DWORD> pids, ppids;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"nginx.exe") == 0 && isOurNginx(pe.th32ProcessID, ver)) {
                pids.push_back(pe.th32ProcessID);
                ppids.push_back(pe.th32ParentProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    for (size_t i = 0; i < pids.size(); ++i) {
        bool parentIsNginx = false;
        for (size_t j = 0; j < pids.size(); ++j)
            if (ppids[i] == pids[j]) { parentIsNginx = true; break; }
        if (!parentIsNginx) return pids[i];
    }
    return pids.empty() ? 0 : pids[0];
}

// Image lives anywhere under our own bin\nginx\ tree (any version).
// Used to spot stray masters (e.g. started by double-click with the bin
// dir as prefix, or left behind by a previous version) that keep holding
// the listen ports and would otherwise wedge the next start / switch.
static bool isAnyOurNginx(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD size = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &size);
    CloseHandle(h);
    if (!ok) return false;
    std::wstring exeDir = toForward(dirOf(path));
    std::wstring ours = toForward(compBinDir(Comp::Nginx));
    std::wstring e = lowerStr(exeDir), o = lowerStr(ours);
    if (e.size() < o.size() + 1) return false;
    return e.compare(0, o.size(), o) == 0 && e[o.size()] == L'/';
}

static std::vector<DWORD> ourNginxPidsVer(const std::wstring& ver) {
    std::vector<DWORD> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"nginx.exe") == 0 && isOurNginx(pe.th32ProcessID, ver))
                out.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

static std::vector<DWORD> allOurNginxPids() {
    std::vector<DWORD> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"nginx.exe") == 0 && isAnyOurNginx(pe.th32ProcessID))
                out.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

// Graceful-quit every installed nginx version via both its data prefix
// (manager-started) and its bin prefix (stray: double-click / script),
// then force-kill leftovers. Runs before (re)start so a leftover master
// holding the listen ports cannot wedge the new instance.
static void stopOurNginxAll() {
    if (allOurNginxPids().empty()) return;
    for (auto& ver : compVersions(Comp::Nginx)) {
        if (!compVersionUsable(Comp::Nginx, ver)) continue;
        std::wstring exe;
        if (!findExe(Comp::Nginx, ver, L"nginx.exe", exe)) continue;
        std::wstring dataPrefix = compDataVerDir(Comp::Nginx, ver);
        std::wstring binPrefix = compBinDirVer(Comp::Nginx, ver);
        runProcessCapture(exe, L"-s quit -p \"" + toForward(dataPrefix) + L"\"", dataPrefix, 3000);
        runProcessCapture(exe, L"-s quit -p \"" + toForward(binPrefix) + L"\"", binPrefix, 3000);
    }
    for (int i = 0; i < 30; ++i) {
        if (allOurNginxPids().empty()) return;
        Sleep(100);
    }
    for (DWORD pid : allOurNginxPids()) killProcessByPid(pid);
    for (int i = 0; i < 30; ++i) {
        if (allOurNginxPids().empty()) return;
        Sleep(100);
    }
}

// `repairPidFile` lets the caller opt into rewriting a stale pidfile. The
// background status pollers must pass false: they run every 2-3s on two
// different threads, and a status *query* that writes the pidfile makes those
// threads race on the same nginx.pid.tmp (one MoveFileEx then fails).
static bool nginxRunningVer(const std::wstring& ver, bool repairPidFile) {
    DWORD pid = readPid(nginxPidFile(ver));
    if (pid && isPidAlive(pid) && isOurNginx(pid, ver)) return true;
    if (!anyNginxRunning(ver)) return false;
    if (repairPidFile) {
        // stale pidfile (e.g. nginx started outside the manager or the pidfile
        // was wiped): repoint it at the live master so `-s reload` / `-s quit`
        // address the right process
        DWORD mp = nginxMasterPid(ver);
        if (mp) writeFileText(nginxPidFile(ver), std::to_wstring(mp));
    }
    return true;
}

// A nginx that was started from bin\nginx\<ver> (double-click or a manual
// command) runs with the stock prefix and ignores the manager's data-prefix
// configuration. It writes its own bin-side pidfile, and nginxRunningVer may
// already have mirrored that PID into the data pidfile. Treat it as a stray
// so Start can clean it up instead of reporting "已在运行".
static bool nginxStrayRunning(const std::wstring& ver) {
    DWORD dataPid = readPid(nginxPidFile(ver));
    std::wstring binPidPath =
        joinPath(joinPath(compBinDirVer(Comp::Nginx, ver), L"logs"), L"nginx.pid");
    DWORD binPid = readPid(binPidPath);
    if (!binPid || !isPidAlive(binPid) || !isOurNginx(binPid, ver)) return false;
    return dataPid == 0 || dataPid == binPid;
}

// ---- postgresql ----
static std::wstring pgDataDir(Comp c, const std::wstring& ver) {
    return compDataVerDir(c, ver);
}

static bool pgRunningVer(Comp c, const std::wstring& ver) {
    std::wstring pidFile = joinPath(pgDataDir(c, ver), L"postmaster.pid");
    DWORD pid = readPid(pidFile);
    return pid && isPidAlive(pid) &&
           processImageIs(pid, compExe(Comp::Postgresql, ver, L"postgres.exe"));
}

// ---- redis ----
static std::wstring redisPidFile(const std::wstring& ver) {
    return joinPath(compDataVerDir(Comp::Redis, ver), L"redis.pid");
}

static bool redisRunningVer(const std::wstring& ver) {
    // Pidfile is the source of truth. A redis started by us always writes
    // <data>/redis/<ver>/redis.pid, and we control the start, so any live
    // instance we own must be in there. Probing with `redis-cli ping` was
    // the wrong fallback: it would happily answer PONG for an unrelated
    // Redis on the same port, or stick around for a few seconds after a
    // clean shutdown while the kernel reclaims the socket — both cases
    // made the UI flicker "running → stopped" right after Stop.
    DWORD pid = readPid(redisPidFile(ver));
    return pid && isPidAlive(pid) &&
           processImageIs(pid, compExe(Comp::Redis, ver, L"redis-server.exe"));
}

// ---- mysql ----
// Windows 上 mysqld **不写 pid 文件**（pid-file 在 my.ini 里只是摆设），所以
// 运行判定和 PG/Redis 的 pid 文件路线不同：与 PHP 的做法一致——扫 Toolhelp 进程
// 表找镜像路径属于 bin\mysql\<版本>\ 的 mysqld.exe。dirIsUnder 而不是裸的前缀
// 比较，否则 8.0 会把别处的 mysqld.exe 认成自己的（任务管理器里常见）。
static std::vector<DWORD> ourMysqldPids(const std::wstring& ver) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    std::wstring ours = compBinDirVer(Comp::Mysql, ver);
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    std::vector<wchar_t> path(1024);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"mysqld.exe") != 0) continue;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!h) continue;
            // Grow the buffer until the image name fits: the install tree can
            // legitimately be deep, and a silent skip here would make Stop
            // report a foreign process while our own server kept the port.
            DWORD size = (DWORD)path.size();
            BOOL ok = QueryFullProcessImageNameW(h, 0, path.data(), &size);
            if (!ok) {
                while (path.size() < 32768 && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
                    path.resize(path.size() * 2);
                    size = (DWORD)path.size();
                    ok = QueryFullProcessImageNameW(h, 0, path.data(), &size);
                }
            }
            CloseHandle(h);
            if (!ok) continue;
            if (dirIsUnder(dirOf(std::wstring(path.data(), size)), ours))
                pids.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

// Data dir lives one level below data\mysql\<ver>\ because --initialize-insecure
// refuses a non-empty directory and my.ini sits next to it (regenerated on
// every start).
static std::wstring myDataDir(Comp c, const std::wstring& ver) {
    return joinPath(compDataVerDir(c, ver), L"data");
}

static bool myRunningVer(const std::wstring& ver) {
    return !ourMysqldPids(ver).empty();
}

// ---- nodejs / pm2 ----

static std::wstring pm2HomeDir() {
    wchar_t home[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"PM2_HOME", home, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return L"";
        return joinPath(home, L".pm2");
    }
    return home;
}

// True when the process image's file name matches exeName, whatever directory
// it lives in. Needed for the pm2 daemon: PM2_HOME is shared per user
// (C:\Users\<user>\.pm2), so a perfectly live daemon may have been started by a
// different node.exe — a system-wide install or another tool. Demanding *our*
// bundled node here reported "not running" for a daemon that was up.
// Matching just the image name still blocks the real hazard, a stale pm2.pid
// whose PID was reused by an unrelated program.
static bool processImageNameIs(DWORD pid, const std::wstring& exeName) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD size = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &size);
    CloseHandle(h);
    if (!ok) return false;
    std::wstring name = path;
    size_t pos = name.find_last_of(L"\\/");
    if (pos != std::wstring::npos) name = name.substr(pos + 1);
    return lowerStr(name) == lowerStr(exeName);
}

// The daemon's RPC endpoint. pm2 for Windows uses a fixed pipe name (its own
// daemon log prints "RPC socket file: \\.\pipe\rpc.sock"), independent of
// PM2_HOME.
static const wchar_t* PM2_RPC_PIPE = L"\\\\.\\pipe\\rpc.sock";

// True when the daemon's RPC endpoint actually accepts connections.
//
// This — not pm2.pid — is what decides whether a pm2 command may run. A stale
// pm2.pid can point at a live node.exe while no pipe exists, and every command
// issued in that state makes the CLI spawn another daemon; that is exactly how
// a storm of hundreds of daemons built up on this machine (each spawn also
// failed, because the endpoint the new daemon tried to create never became
// connectable).
//
// Opening and immediately closing the pipe is a plain connect/disconnect, which
// the daemon already handles for every CLI that exits, so probing is safe.
// 0 when the endpoint accepts a connection, otherwise the Win32 error from
// CreateFileW. ERROR_ACCESS_DENIED here has a concrete cause worth naming in
// the UI: a lower-integrity process probing a daemon running at a higher
// integrity level (see currentProcessIntegrityRid below).
static DWORD pm2PipeProbe() {
    HANDLE h = CreateFileW(PM2_RPC_PIPE, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(h);
    return 0;
}

static bool pm2PipeReachable() { return pm2PipeProbe() == 0; }

// Circuit breaker. When the daemon cannot be brought up, hammering it on every
// poll is what turns a broken daemon into a spawn storm: each failed command
// starts another daemon. After a failure the manager stops touching pm2 for a
// while instead.
static const DWORD PM2_COOLDOWN_MS = 30000;
// Touched by the pm2 poller and by whatever operation thread is calling into
// pm2, so it has to be an atomic rather than a bare DWORD.
static std::atomic<DWORD> g_pm2DownUntil{0};

static bool pm2InCooldown() {
    // Wrap-safe comparison: true while now is still before the deadline.
    DWORD until = g_pm2DownUntil.load();
    return until != 0 && (long)(GetTickCount() - until) < 0;
}

static void pm2MarkDown() {
    g_pm2DownUntil.store(GetTickCount() + PM2_COOLDOWN_MS);
}

// True iff the pm2 God daemon is actually usable: its pidfile points at a live
// node process AND its RPC endpoint answers. Checked without invoking the CLI,
// because `pm2 ping` / `pm2 pid` / `pm2 jlist` all re-spawn the daemon when it
// is stopped.
static bool nodeDaemonRunning() {
    std::wstring homeDir = pm2HomeDir();
    if (homeDir.empty()) return false;
    DWORD pid = readPid(joinPath(homeDir, L"pm2.pid"));
    if (pid == 0 || !isPidAlive(pid)) return false;
    if (!processImageNameIs(pid, L"node.exe")) return false;   // stale pid, reused
    if (!pm2PipeReachable()) return false;                     // endpoint gone
    return true;
}

// Locate a usable pm2 and describe how to invoke it. A pm2.cmd is run
// directly; a pm2.js has to be handed to the bundled node.exe, because handing
// a .js file to CreateProcess always fails with ERROR_BAD_EXE_FORMAT — that
// fallback used to look implemented but could never run.
static bool nodePm2Cmd(const std::wstring& ver, std::wstring& exe, std::wstring& argPrefix) {
    auto tryDir = [&](const std::wstring& v) -> bool {
        std::wstring verDir = compBinDirVer(Comp::Nodejs, v);
        std::wstring cmd = joinPath(verDir, L"pm2.cmd");
        if (fileExists(cmd)) { exe = cmd; argPrefix.clear(); return true; }
        std::wstring js = joinPath(verDir, L"node_modules\\pm2\\bin\\pm2.js");
        if (fileExists(js)) {
            std::wstring node = joinPath(verDir, L"node.exe");
            if (!fileExists(node)) return false;
            exe = node;
            argPrefix = L"\"" + toForward(js) + L"\" ";
            return true;
        }
        return false;
    };
    // 1) The configured version's own pm2.
    if (tryDir(ver)) return true;
    // 2) Official Node zips ship no pm2, so a freshly installed version has
    //    none of its own (the recurring "resurrect 失败" on this machine).
    //    Reuse an installed sibling version's copy before consulting PATH:
    //    PATH may carry nothing usable, or may point at a directory that is
    //    older than anything installed here.
    for (const auto& v : compVersions(Comp::Nodejs)) {
        if (v == ver) continue;
        if (tryDir(v)) return true;
    }
    // fall back to pm2 in system PATH (global npm install)
    wchar_t buf[4096];
    DWORD n = GetEnvironmentVariableW(L"PATH", buf, 4096);
    if (n > 0) {
        std::wstring path(buf, n);
        std::wstringstream ss(path);
        std::wstring dir;
        while (std::getline(ss, dir, L';')) {
            std::wstring cand = joinPath(trimStr(dir), L"pm2.cmd");
            if (fileExists(cand)) { exe = cand; argPrefix.clear(); return true; }
        }
    }
    exe.clear();
    argPrefix.clear();
    return false;
}

bool nodePm2Installed() {
    ComponentStatus st = compStatus(Comp::Nodejs);
    if (!st.installed) return false;
    std::wstring pm2, prefix;
    return nodePm2Cmd(st.currentVersion, pm2, prefix);
}

// pm2's Windows daemon talks over the named pipe \\.\pipe\rpc.sock. When the
// daemon dies (or was force-killed, leaving pm2.pid behind) the CLI spawns a
// fresh daemon and tries to connect in the same breath; Windows answers that
// connect with EPERM instead of ENOENT, and the user gets a 30-line stack:
//     Error: connect EPERM \\.\pipe\rpc.sock
//     [PM2] Spawning PM2 daemon with pm2_home=...
// Recognize it so callers can retry once and report something actionable.
static bool pm2DaemonHandshakeError(const std::wstring& output) {
    return output.find(L"EPERM") != std::wstring::npos ||
           output.find(L"EPIPE") != std::wstring::npos ||
           output.find(L"rpc.sock") != std::wstring::npos ||
           output.find(L"Spawning PM2 daemon") != std::wstring::npos;
}

// Commands that only read state must never be the reason a daemon gets spawned:
// if the daemon is down they have nothing to report anyway.
static bool pm2CmdIsReadOnly(const std::vector<std::wstring>& args) {
    if (args.empty()) return false;
    const std::wstring& a = args[0];
    return a == L"jlist" || a == L"list" || a == L"ls" || a == L"status" ||
           a == L"ping" || a == L"pid";
}

// Wait for a daemon to become reachable. Polls the pipe (never the CLI), so
// waiting cannot itself spawn anything.
static bool waitForPm2Daemon(int timeoutMs) {
    for (int waited = 0; waited <= timeoutMs; waited += 250) {
        if (nodeDaemonRunning()) return true;
        Sleep(250);
    }
    return nodeDaemonRunning();
}

// The current process token's integrity RID (0x1000 Low, 0x2000 Medium,
// 0x3000 High), or 0 when it cannot be queried. Windows lowers the token to
// the executable file's integrity label: an executable under a Low-labeled
// directory runs at Low and can neither connect to the pm2 daemon's Medium/
// High pipe nor append to the existing pm2.log / pm2.pid in %USERPROFILE%
// (connect EPERM + open EPERM). Surface that as a real cause in the error.
static DWORD currentProcessIntegrityRid() {
    struct MandatoryLabel { SID_AND_ATTRIBUTES Label; };
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return 0;
    DWORD len = 0;
    GetTokenInformation(tok, (TOKEN_INFORMATION_CLASS)25 /* TokenIntegrityLevel */,
                        nullptr, 0, &len);
    DWORD rid = 0;
    if (len > 0) {
        std::vector<BYTE> buf(len);
        if (GetTokenInformation(tok, (TOKEN_INFORMATION_CLASS)25, buf.data(), len, &len)) {
            MandatoryLabel* ml = reinterpret_cast<MandatoryLabel*>(buf.data());
            PUCHAR count = GetSidSubAuthorityCount(ml->Label.Sid);
            if (count && *count > 0) rid = *GetSidSubAuthority(ml->Label.Sid, *count - 1);
        }
    }
    CloseHandle(tok);
    return rid;
}

static RunResult runPm2(const std::vector<std::wstring>& args, int timeoutMs = 15000) {
    std::wstring ver = iniGet(L"ver.nodejs", L"");
    if (ver.empty()) return {};
    RunResult empty;
    std::wstring verDir = compBinDirVer(Comp::Nodejs, ver);
    if (!dirExists(verDir)) return empty;

    // Circuit breaker: while the daemon is known-broken, do not touch pm2 at
    // all. Every failed pm2 command spawns another daemon, so retrying on a
    // broken install is what escalates a single failure into a storm.
    // Report the cooldown instead of an empty result: callers turn empty
    // output into the misleading generic "pm2 resurrect 失败".
    if (pm2InCooldown()) {
        DWORD left = g_pm2DownUntil.load() - GetTickCount();
        DWORD secs = left > 0 ? left / 1000 + 1 : 1;
        empty.output = L"pm2 守护进程刚刚启动失败，处于 30 秒保护冷却期，请约 " +
                       std::to_wstring(secs) + L" 秒后重试";
        return empty;
    }

    std::wstring pm2, argPrefix;
    if (!nodePm2Cmd(ver, pm2, argPrefix)) {
        empty.output = L"未找到可用的 pm2 命令：当前 Node.js 版本目录（" + verDir +
                       L"）中没有 pm2.cmd，PATH 中也没有 pm2.cmd。"
                       L"请把 pm2 安装到该版本目录，或复用其他版本目录中的 pm2 包与 pm2.cmd。";
        return empty;
    }
    std::wstring cmdArgs = argPrefix;
    for (auto& a : args) {
        if (!cmdArgs.empty() && cmdArgs.back() != L' ') cmdArgs += L" ";
        cmdArgs += a;
    }
    std::wstring wd = verDir;
    // prepend the portable node dir to PATH so `node` (used by pm2 daemon and
    // forked apps) resolves to LNPP's bundled node, not a system-wide install
    wchar_t pathBuf[32768];
    DWORD n = GetEnvironmentVariableW(L"PATH", pathBuf, 32768);
    std::wstring path = wd + L";" + (n > 0 ? std::wstring(pathBuf, n) : L"");
    std::map<std::wstring, std::wstring> env = {{L"PATH", path}};

    // Only run a command when the daemon's RPC endpoint is reachable. A
    // read-only command has nothing to report otherwise, and a write command
    // must not be what spawns a daemon: that spawn races the socket and is
    // the documented source of the rpc.sock EPERM failure.
    if (!nodeDaemonRunning()) {
        if (pm2CmdIsReadOnly(args)) return empty;
        // Give an operator-requested start exactly one chance to bring the
        // daemon up, then require the endpoint to actually answer.
        runProcessCapture(pm2, argPrefix + L"ping", wd, 20000, env);
        if (!waitForPm2Daemon(5000)) {
            DWORD probeErr = pm2PipeProbe();
            DWORD myRid = currentProcessIntegrityRid();
            logMsg(L"pm2", L"守护进程无法启动，进入 30s 冷却: " + args[0] +
                            L"（rpc.sock 探测错误 " + std::to_wstring(probeErr) +
                            L"，当前进程完整性 RID=" + std::to_wstring(myRid) + L"）");
            pm2MarkDown();
            if (myRid > 0 && myRid < 0x2000 /* SECURITY_MANDATORY_MEDIUM_RID */) {
                empty.output = L"pm2 守护进程不可用：当前管理器以低完整性级别运行（令牌完整性 RID=" +
                               std::to_wstring(myRid) +
                               L"），无法访问 \\\\.\\pipe\\rpc.sock 或 pm2 的用户目录。"
                               L"这通常是因为管理器所在目录带有 Low Mandatory Level 完整性标签，"
                               L"其中的 node.exe 会继承该标签并以低完整性运行；"
                               L"请清除该目录的 Low 完整性标签后重新启动管理器。";
            } else {
                empty.output = L"pm2 守护进程不可用（\\\\.\\pipe\\rpc.sock 不存在或无法访问）。"
                               L"已暂停 30 秒内的后续调用以避免反复拉起守护进程，"
                               L"请稍后重试或在任务管理器结束残留的 pm2 守护进程。";
            }
            return empty;
        }
    }

    RunResult r = runProcessCapture(pm2, cmdArgs, wd, timeoutMs, env);

    // A working command proves the daemon is healthy again: clear any
    // cooldown so normal polling resumes immediately.
    if (r.ok) g_pm2DownUntil.store(0);

    // A handshake failure means the endpoint died under us. Do NOT retry:
    // the retry is what doubled the spawn rate during the storm. Cool down
    // and tell the caller what happened.
    if (!r.ok && pm2DaemonHandshakeError(r.output)) {
        logMsg(L"pm2", L"守护进程握手失败，进入 30s 冷却: " + args[0] + L" / " + r.output);
        pm2MarkDown();
        r.output = L"pm2 守护进程状态异常（连接 \\\\.\\pipe\\rpc.sock 失败）。"
                   L"已在 30 秒内停止后续 pm2 调用，避免不断拉起新的守护进程；"
                   L"请稍后重试。\r\n--- pm2 输出 ---\r\n" + r.output;
    }
    return r;
}

// ============================ Common lifecycle ============================

bool compIsRunning(Comp c) {
    ComponentStatus st;
    st.currentVersion = iniGet(std::wstring(L"ver.") + compName(c), L"");
    if (st.currentVersion.empty()) return false;
    if (!compVersionUsable(c, st.currentVersion)) return false;
    switch (c) {
        case Comp::Nginx:      return nginxRunningVer(st.currentVersion, /*repairPidFile=*/true);
        case Comp::Postgresql: return pgRunningVer(c, st.currentVersion);
        case Comp::Redis:      return redisRunningVer(st.currentVersion);
        case Comp::Mysql:      return myRunningVer(st.currentVersion);
        case Comp::Nodejs:
            return nodeDaemonRunning();
        // Any php-cgi answering on any port means the component is up; the
        // per-version detail is what phpListPool() reports.
        case Comp::Php:        return phpAnyRunning();
        default: return false;
    }
}

// Lightweight liveness probe for background polling: identical to
// compIsRunning except nginx never rewrites the pidfile and Redis checks the
// pidfile only (no redis-cli spawn). Both pollers run on worker threads at the
// same time, so this path must stay free of side effects.
bool compRunningQuick(Comp c) {
    std::wstring ver = iniGet(std::wstring(L"ver.") + compName(c), L"");
    if (ver.empty()) return false;
    if (!dirExists(compBinDirVer(c, ver))) return false;
    switch (c) {
        case Comp::Nginx:      return nginxRunningVer(ver, /*repairPidFile=*/false);
        case Comp::Postgresql: return pgRunningVer(c, ver);
        case Comp::Redis: {
            DWORD pid = readPid(redisPidFile(ver));
            return isPidAlive(pid);
        }
        case Comp::Nodejs:     return nodeDaemonRunning();
        // ourMysqldPids() only reads the process table (no spawn, no file
        // write), so the poller can use the same probe the real check uses —
        // unlike Redis, where the pidfile shortcut exists only for polling.
        case Comp::Mysql:      return myRunningVer(ver);
        // phpRunning() only tests whether a port is bound — no process spawn,
        // no pid file write — so it is safe to call from the poller too.
        case Comp::Php:        return phpAnyRunning();
        default: return false;
    }
}

// ---- Component log rotation ----
// nginx / redis / postgresql append to their log files for as long as they run,
// so a portable stack that is used daily accumulates logs without bound.
// Rotation can only happen while the component is *down*: on Windows a file a
// running server holds open cannot be renamed or deleted (the servers do not
// open their logs with FILE_SHARE_DELETE), and truncating a live log would just
// leave the writer appending at its old offset. compStart() therefore calls
// this right before spawning.
static const ULONGLONG COMP_LOG_MAX_BYTES = 8ull * 1024 * 1024;
static const int COMP_LOG_KEEP = 2;   // keep x.log.1 .. x.log.N

static void rotateOneLog(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;   // missing, or still held by a server
    LARGE_INTEGER size = {};
    BOOL gotSize = GetFileSizeEx(h, &size);
    CloseHandle(h);
    if (!gotSize || (ULONGLONG)size.QuadPart <= COMP_LOG_MAX_BYTES) return;

    DeleteFileW((path + L"." + std::to_wstring(COMP_LOG_KEEP)).c_str());
    for (int i = COMP_LOG_KEEP - 1; i >= 1; --i) {
        MoveFileExW((path + L"." + std::to_wstring(i)).c_str(),
                    (path + L"." + std::to_wstring(i + 1)).c_str(),
                    MOVEFILE_REPLACE_EXISTING);
    }
    if (MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING)) {
        logMsg(L"log", L"日志已轮转: " + path);
    }
}

// See the note above: the caller guarantees the component is not running.
void rotateCompLogs(Comp c, const std::wstring& ver) {
    if (ver.empty()) return;
    switch (c) {
        case Comp::Nginx: {
            std::wstring dir = joinPath(compDataVerDir(Comp::Nginx, ver), L"logs");
            rotateOneLog(joinPath(dir, L"access.log"));
            rotateOneLog(joinPath(dir, L"error.log"));
            return;
        }
        case Comp::Postgresql:
            rotateOneLog(joinPath(logsDir(), L"postgresql-" + ver + L".log"));
            return;
        case Comp::Redis:
            rotateOneLog(joinPath(logsDir(), L"redis-" + ver + L".log"));
            return;
        // mysqld keeps appending to log-error for as long as it runs, and it
        // holds the file open — same rotation rule as the other servers.
        case Comp::Mysql:
            rotateOneLog(joinPath(logsDir(), L"mysql-" + ver + L".log"));
            return;
        default:
            // nodejs: pm2 keeps its own logs under %USERPROFILE%\.pm2\logs.
            // php: php-cgi has no -l style log switch; its diagnostics go into
            // the FastCGI response (display_errors), so there is no file to
            // rotate here.
            return;
    }
}

// ============================ Housekeeping ============================
// Every PostgreSQL version switch leaves two artefacts behind: a full copy of
// the old cluster (data\postgresql\<ver>.old-<stamp>, ~120 MB) and a full
// pg_dumpall in backup\. Nothing pruned them, so on this machine the directory
// had reached 32 copies / 3.9 GB. Both are now trimmed, and the dropped ones go
// to the Recycle Bin rather than straight to the void: they are the only way
// back if a restore turns out to have been lossy.

static int keepCount(const wchar_t* key, int def) {
    std::wstring v = iniGet(key, L"");
    if (v.empty()) return def;
    int n = _wtoi(v.c_str());
    return n >= 0 ? n : def;
}

static ULONGLONG treeBytes(const std::wstring& path) {
    if (fileExists(path)) {
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d))
            return ((ULONGLONG)d.nFileSizeHigh << 32) | d.nFileSizeLow;
        return 0;
    }
    ULONGLONG total = 0;
    for (auto& sub : listSubDirs(path)) total += treeBytes(joinPath(path, sub));
    for (auto& f : listFiles(path, L"*")) total += treeBytes(joinPath(path, f));
    return total;
}

// Recycle Bin delete, so pruning stays reversible.
static bool recycleTree(const std::wstring& path) {
    if (!dirExists(path) && !fileExists(path)) return true;
    std::wstring p = path;
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    p.push_back(L'\0');
    p.push_back(L'\0');
    SHFILEOPSTRUCTW op = {0};
    op.wFunc = FO_DELETE;
    op.pFrom = p.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

// The trailing ".old-20260922_065605" / ".failed-..." stamp sorts correctly as
// text, so newest-first is a plain string comparison on that suffix.
static bool stampOf(const std::wstring& name, const wchar_t* marker, std::wstring& stamp) {
    size_t p = name.rfind(marker);
    if (p == std::wstring::npos) return false;
    stamp = name.substr(p + wcslen(marker));
    return !stamp.empty();
}

static void pruneStaleDataCopies(Comp c) {
    int keep = keepCount(L"keep.datacopies", 2);
    std::wstring root = compDataDir(c);
    struct Entry { std::wstring path, stamp; };
    std::vector<Entry> stale;
    for (auto& name : listSubDirs(root)) {
        std::wstring stamp;
        // ".before-restore-" belongs here too: pgRestoreBackup() parks the
        // pre-restore cluster under that name, and without it every restore
        // leaked another full copy that this cleanup could never see.
        if (stampOf(name, L".before-restore-", stamp) ||
            stampOf(name, L".old-", stamp) ||
            stampOf(name, L".failed-", stamp))
            stale.push_back({ joinPath(root, name), stamp });
    }
    if ((int)stale.size() <= keep) return;
    std::sort(stale.begin(), stale.end(),
              [](const Entry& a, const Entry& b) { return a.stamp > b.stamp; });
    ULONGLONG freed = 0;
    int dropped = 0;
    for (size_t i = (size_t)keep; i < stale.size(); ++i) {
        ULONGLONG sz = treeBytes(stale[i].path);
        if (recycleTree(stale[i].path)) { freed += sz; ++dropped; }
    }
    if (dropped > 0) {
        logMsg(L"maint", L"清理旧数据副本 " + std::to_wstring(dropped) + L" 个 (" +
                         std::to_wstring(freed / (1024 * 1024)) + L" MB)，已移入回收站");
    }
}

static void pruneOldBackups() {
    int keep = keepCount(L"keep.backups", 10);
    std::wstring dir = backupDir();
    auto files = listFiles(dir, L"sql");
    if ((int)files.size() <= keep) return;
    std::sort(files.begin(), files.end(), std::greater<std::wstring>());
    ULONGLONG freed = 0;
    int dropped = 0;
    for (size_t i = (size_t)keep; i < files.size(); ++i) {
        ULONGLONG sz = treeBytes(joinPath(dir, files[i]));
        if (recycleTree(joinPath(dir, files[i]))) { freed += sz; ++dropped; }
    }
    if (dropped > 0) {
        logMsg(L"maint", L"清理旧备份 " + std::to_wstring(dropped) + L" 个 (" +
                         std::to_wstring(freed / (1024 * 1024)) + L" MB)，已移入回收站");
    }
}

bool compStart(Comp c, std::wstring& err) {
    std::unique_lock<std::recursive_mutex> lk(g_compOpMtx[(int)c], std::try_to_lock);
    if (!lk.owns_lock()) { err = kCompBusyMsg; return false; }
    ComponentStatus st = compStatus(c);
    if (!st.installed) { err = L"组件未安装（bin 下无版本目录）"; return false; }
    bool alreadyRunning =
        st.running && (c != Comp::Nginx || !nginxStrayRunning(st.currentVersion));
    // A live pm2 daemon with an empty app list is NOT "already running": the
    // apps are simply gone (pm2 kill, a crash, or a resurrect that never ran).
    // Returning 已在运行 here is what left the Node page permanently empty while
    // the daemon happily answered every poll.
    if (alreadyRunning && c == Comp::Nodejs && nodePm2List().empty()) {
        alreadyRunning = false;
    }
    if (alreadyRunning) {
        err = L"已在运行";
        return false;
    }
    std::wstring ver = st.currentVersion;
    // We are down here, which is the only window in which the component's logs
    // can be rotated on Windows (see rotateCompLogs).
    rotateCompLogs(c, ver);
    // Starting a component is a natural maintenance window: the PostgreSQL
    // version switch leaves a full copy of the old cluster behind every time,
    // and the backup folder grows by one full dump per migration. MySQL gets
    // the same treatment for the .before-restore- copies its restore leaves.
    if (c == Comp::Postgresql || c == Comp::Mysql) {
        pruneStaleDataCopies(c);
        pruneOldBackups();
    }

    switch (c) {
        case Comp::Nginx: {
            if (!genNginxConfig(ver)) { err = L"生成 nginx 配置失败"; return false; }
            std::wstring exe;
            if (!findExe(Comp::Nginx, ver, L"nginx.exe", exe)) {
                err = L"未找到 nginx.exe"; return false;
            }
            // Validate config
            std::wstring tOut;
            if (!nginxTestConfig(ver, tOut)) {
                err = L"nginx -t 校验失败:\n" + tOut;
                return false;
            }
            // Clear leftover masters (other version / stray prefix) still
            // holding the listen ports; otherwise the new master exits on
            // bind conflict and start fails with "no process detected".
            stopOurNginxAll();
            std::wstring prefix = compDataVerDir(Comp::Nginx, ver);
            ProcInfo pi;
            if (!startProcessDetached(exe, L"-p \"" + toForward(prefix) + L"\"", prefix, pi)) {
                err = L"启动 nginx 失败"; return false;
            }
            // Give it a moment to write pid file
            bool up = false;
            for (int i = 0; i < 20 && !up; ++i) {
                if (nginxRunningVer(ver, /*repairPidFile=*/true)) up = true;
                else Sleep(100);
            }
            // startProcessDetached() hands the caller the process handle; not
            // closing it leaked one handle per start (a tray-resident manager
            // that is started/stopped all day would creep towards the limit).
            CloseHandle(pi.hProcess);
            if (!up) { err = L"nginx 启动后未检测到进程"; return false; }
            return true;
        }
        case Comp::Postgresql: {
            std::wstring dataDir = pgDataDir(c, ver);
            if (!pgDataInitialized(ver)) {
                err = L"数据库尚未初始化，请先点击「初始化数据库」";
                return false;
            }
            std::wstring pgCtl;
            if (!findExe(Comp::Postgresql, ver, L"pg_ctl.exe", pgCtl)) {
                err = L"未找到 pg_ctl.exe"; return false;
            }
            std::wstring logFile = joinPath(logsDir(), L"postgresql-" + ver + L".log");
            std::wstring args = L"-D \"" + dataDir + L"\" -l \"" + logFile + L"\" start -w";
            ProcInfo pi;
            if (!startProcessDetached(pgCtl, args, compBinDirVer(c, ver), pi)) {
                err = L"启动 PostgreSQL 失败"; return false;
            }
            // wait for it
            WaitForSingleObject(pi.hProcess, 30000);
            CloseHandle(pi.hProcess);
            if (!pgRunningVer(c, ver)) {
                err = L"PostgreSQL 启动失败，请查看日志 " + logFile;
                return false;
            }
            return true;
        }
        case Comp::Mysql: {
            // Regenerate my.ini on every start, exactly like Redis: the port
            // only reaches the server through this render, and the template
            // ends in !includedir so hand-written .cnf files under conf.d\
            // survive it. Editing the generated my.ini directly is overwritten.
            if (!genMyConfig(ver)) { err = L"生成 MySQL 配置失败"; return false; }
            if (!myDataInitialized(c, ver)) {
                err = L"数据库尚未初始化，请先点击「初始化数据库」";
                return false;
            }
            std::wstring port = mysqlPort();
            // Refuse before spawning when the port is already held by something
            // that is not ours: our mysqld would fail to bind and exit, while
            // the readiness loop below could mistake (dying own process +
            // foreign listener) for a healthy start — and the next client call
            // would then die with a confusing 2013 against the stranger.
            // TIME_WAIT leftovers are not counted (tcpPortListening only sees
            // LISTEN), so a just-stopped own server never trips this.
            if (validPort(port) && !myRunningVer(ver) && tcpPortListening(port)) {
                err = L"端口 " + port + L" 已被其他程序占用（不是本管理器的 MySQL），" +
                      L"请先释放该端口，或改 mysql.port 后重试";
                return false;
            }
            std::wstring mysqld;
            if (!findExe(Comp::Mysql, ver, L"mysqld.exe", mysqld)) {
                err = L"未找到 mysqld.exe"; return false;
            }
            // --defaults-file must be the FIRST argument; the paths inside the
            // ini are absolute, so the working directory is only a fallback for
            // mysqld looking up its share\ directory relative to basedir.
            std::wstring ini = joinPath(compDataVerDir(Comp::Mysql, ver), L"my.ini");
            ProcInfo pi;
            if (!startProcessDetached(mysqld, L"--defaults-file=\"" + ini + L"\"",
                                      compBinDirVer(c, ver), pi)) {
                err = L"启动 MySQL 失败"; return false;
            }
            std::wstring logFile = joinPath(logsDir(), L"mysql-" + ver + L".log");
            // Two conditions, not one: a foreign mysqld squatting on the port
            // must not be reported as "started", and our own server must not be
            // reported ready while it is still crunching through InnoDB
            // recovery. Startup takes longer than the other servers here.
            // Break early when our own process is gone (bad my.ini, failed
            // bind): waiting out the clock only delays the log pointer below.
            bool up = false;
            for (int i = 0; i < 200; ++i) {
                if (!myRunningVer(ver)) break;
                if (validPort(port) && tcpPortListening(port)) {
                    up = true;
                    break;
                }
                Sleep(100);
            }
            CloseHandle(pi.hProcess);
            if (!up) {
                err = L"MySQL 启动后 20 秒内未就绪，请查看日志 " + logFile +
                      L"（常见原因：端口被其他程序占用，或 my.ini 写了该版本不支持的变量）";
                return false;
            }
            return true;
        }
        case Comp::Redis: {
            if (!genRedisConfig(ver)) { err = L"生成 redis 配置失败"; return false; }
            std::wstring exe;
            if (!findExe(Comp::Redis, ver, L"redis-server.exe", exe)) {
                err = L"未找到 redis-server.exe"; return false;
            }
            std::wstring conf = joinPath(compDataVerDir(Comp::Redis, ver), L"redis.conf");
            ProcInfo pi;
            if (!startProcessDetached(exe, L"\"" + conf + L"\"", compBinDirVer(c, ver), pi)) {
                err = L"启动 Redis 失败"; return false;
            }
            bool up = false;
            for (int i = 0; i < 20 && !up; ++i) {
                if (redisRunningVer(ver)) up = true;
                else Sleep(100);
            }
            CloseHandle(pi.hProcess);
            if (!up) { err = L"Redis 启动后未检测到进程"; return false; }
            return true;
        }
        case Comp::Nodejs: {
            // pm2 apps commonly depend on Redis (a refused 6379 connection makes
            // them exit right after start, which pm2 then reports as a crashed
            // app). Bring Redis up first unless the user is starting it itself.
            // This path does NOT hold the Redis component lock, so if the user's
            // own Redis start is already in flight this fails fast on purpose —
            // two servers on one port would be worse.
            ComponentStatus rs = compStatus(Comp::Redis);
            if (rs.installed && !rs.running) {
                std::wstring rerr;
                if (!compStart(Comp::Redis, rerr)) {
                    // Not fatal either way: the app may not need Redis at all.
                    // Distinguish "another operation already owns Redis" — the
                    // expected outcome under autostart, which fires all four
                    // components in parallel — from a real failure, so the log
                    // says what happened instead of implying a fault.
                    if (compIsBusy(rerr))
                        logMsg(L"pm2", L"启动 Node.js 前跳过自动启动 Redis：另一个操作正在启动它");
                    else
                        logMsg(L"pm2", L"启动 Node.js 前自动启动 Redis 失败: " + rerr);
                }
            }
            // pm2 resurrect restores previously saved processes
            std::wstring e;
            if (!nodePm2Resurrect(e)) {
                err = e;
                return false;
            }
            return true;
        }
        case Comp::Php: {
            // PHP is the one component with more than one instance: every
            // installed version gets its own php-cgi on its own port, because
            // projects are routinely pinned to different PHP versions and a
            // single global "current version" would break half of them. The
            // overview's 启动 therefore means "start all of them", and a failure
            // in one version is reported without aborting the others.
            std::vector<std::wstring> vers = compVersions(Comp::Php);
            if (vers.empty()) { err = L"未找到 PHP 版本"; return false; }
            std::wstring failed;
            int started = 0;
            for (const std::wstring& v : vers) {
                std::wstring perr;
                if (phpStart(v, perr)) {
                    ++started;
                } else {
                    if (!failed.empty()) failed += L"；";
                    failed += v + L": " + perr;
                    logMsg(L"php", L"启动 PHP " + v + L" 失败: " + perr);
                }
            }
            if (started == 0) { err = failed.empty() ? L"PHP 启动失败" : failed; return false; }
            if (!failed.empty()) logMsg(L"php", L"部分 PHP 版本启动失败 -> " + failed);
            return true;
        }
        default: return false;
    }
}

bool compStop(Comp c, std::wstring& err) {
    std::unique_lock<std::recursive_mutex> lk(g_compOpMtx[(int)c], std::try_to_lock);
    if (!lk.owns_lock()) { err = kCompBusyMsg; return false; }
    ComponentStatus st = compStatus(c);
    if (!st.installed) { err = L"组件未安装"; return false; }
    std::wstring ver = st.currentVersion;

    switch (c) {
        case Comp::Nginx: {
            std::wstring exe;
            if (!findExe(Comp::Nginx, ver, L"nginx.exe", exe)) {
                err = L"未找到 nginx.exe"; return false;
            }
            std::wstring prefix = compDataVerDir(Comp::Nginx, ver);
            // Graceful quit first: `-s quit` is *asynchronous* — the master
            // waits for workers to finish in-flight requests before exiting.
            // The old code checked the pidfile immediately after sending the
            // signal (still alive, of course) and force-killed, so the
            // graceful shutdown never actually happened. Poll up to 3s first.
            runProcessCapture(exe, L"-s quit -p \"" + toForward(prefix) + L"\"",
                              prefix, 10000);
            // Strays started with the bin dir as prefix (double-click etc.)
            // ignore signals sent to the data prefix; try that prefix too.
            std::wstring binPrefix = compBinDirVer(Comp::Nginx, ver);
            runProcessCapture(exe, L"-s quit -p \"" + toForward(binPrefix) + L"\"",
                              binPrefix, 5000);
            for (int i = 0; i < 30; ++i) {
                if (!nginxRunningVer(ver, /*repairPidFile=*/true)) return true;
                Sleep(100);
            }
            // grace period exhausted: force kill every process of this
            // version (the pidfile alone misses twin masters started
            // outside the manager - exactly how the ports stay wedged)
            for (DWORD pid : ourNginxPidsVer(ver)) killProcessByPid(pid);
            for (int i = 0; i < 30; ++i) {
                if (!nginxRunningVer(ver, /*repairPidFile=*/true)) return true;
                Sleep(100);
            }
            err = L"nginx 无法停止";
            return false;
        }
        case Comp::Postgresql: {
            std::wstring pgCtl;
            if (!findExe(Comp::Postgresql, ver, L"pg_ctl.exe", pgCtl)) {
                err = L"未找到 pg_ctl.exe"; return false;
            }
            std::wstring dataDir = pgDataDir(c, ver);
            RunResult r = runProcessCapture(pgCtl,
                L"-D \"" + dataDir + L"\" stop -m fast -w",
                compBinDirVer(c, ver), 30000);
            if (!r.ok) {
                // force kill postmaster pid
                std::wstring pidFile = joinPath(dataDir, L"postmaster.pid");
                DWORD pid = readPid(pidFile);
                if (processImageIs(pid, compExe(Comp::Postgresql, ver, L"postgres.exe")))
                    killProcessByPid(pid);
            }
            if (pgRunningVer(c, ver)) {
                // Never return false with an empty err: callers prefix it
                // ("停止数据库失败: " + err) and an empty reason is useless.
                err = r.output.empty() ? L"pg_ctl stop 未能停止 postmaster" : r.output;
                return false;
            }
            return true;
        }
        case Comp::Mysql: {
            std::wstring port = mysqlPort();
            if (!validPort(port)) port = L"3306";
            // Graceful first: mysqladmin shutdown flushes and exits cleanly.
            // The password rides in a temp --defaults-extra-file, never as a
            // -p argument (that shows up in every process listing on the box).
            // A wrong or unset password must not abort the stop — the kill
            // fallback below still gets the server down, and InnoDB recovers
            // from an unclean exit on the next start.
            std::wstring mysqladmin;
            if (findExe(Comp::Mysql, ver, L"mysqladmin.exe", mysqladmin)) {
                std::wstring creds, cerr;
                if (myCredsFile(creds, cerr)) {
                    runProcessCapture(mysqladmin,
                        L"--defaults-extra-file=" + myQuoteClientArg(creds) +
                        L" -h 127.0.0.1 -P " + port + L" -u " + myUser() + L" shutdown",
                        compBinDirVer(c, ver), 45000);
                    DeleteFileW(creds.c_str());
                } else {
                    logMsg(L"mysql", L"无法准备 mysqladmin 凭据: " + cerr);
                }
            }
            // Fallback / cleanup: every mysqld of this version. Killing mysqld
            // is not data loss (InnoDB crash recovery on the next start), it is
            // just less tidy than a shutdown.
            for (DWORD pid : ourMysqldPids(ver)) killProcessByPid(pid);
            for (int i = 0; i < 50; ++i) {
                if (!myRunningVer(ver)) return true;
                Sleep(100);
            }
            // Never return false with an empty err: callers prefix it.
            if (validPort(mysqlPort()) && tcpPortListening(mysqlPort()))
                err = L"MySQL 已无法停止，端口 " + mysqlPort() + L" 仍被其他 mysqld 占用";
            else
                err = L"MySQL 无法停止";
            return false;
        }
        case Comp::Redis: {
            // try shutdown via redis-cli
            std::wstring cli;
            std::wstring rport = redisPort();
            if (!validPort(rport)) rport = L"6379";
            if (findExe(Comp::Redis, ver, L"redis-cli.exe", cli)) {
                runProcessCapture(cli, L"-p " + rport + L" shutdown nosave",
                                  compBinDirVer(c, ver), 5000);
            }
            DWORD pid = readPid(redisPidFile(ver));
            if (processImageIs(pid, compExe(Comp::Redis, ver, L"redis-server.exe")))
                killProcessByPid(pid);
            for (int i = 0; i < 30; ++i) {
                if (!redisRunningVer(ver)) return true;
                Sleep(100);
            }
            err = L"Redis 无法停止";
            return false;
        }
        case Comp::Nodejs: {
            RunResult r = runPm2({L"kill"}, 8000);
            if (r.ok) return true;
            // fallback: kill the pm2 daemon process
            RunResult jl = runPm2({L"pid"}, 5000);
            if (jl.ok) {
                std::wstring pidStr = trimStr(jl.output);
                if (!pidStr.empty()) {
                    DWORD pid = (DWORD)_wtoi(pidStr.c_str());
                    if (isPidAlive(pid)) killProcessByPid(pid);
                }
            }
            err = r.output.empty() ? L"pm2 kill 失败" : r.output;
            return !compIsRunning(Comp::Nodejs);
        }
        case Comp::Php: {
            // Mirror of compStart: every version gets stopped, and the first
            // failure is reported while the rest still get their chance.
            std::vector<std::wstring> vers = compVersions(Comp::Php);
            if (vers.empty()) { err = L"未找到 PHP 版本"; return false; }
            std::wstring failed;
            int stopped = 0;
            for (const std::wstring& v : vers) {
                std::wstring perr;
                if (phpStop(v, perr)) {
                    ++stopped;
                } else {
                    if (!failed.empty()) failed += L"；";
                    failed += v + L": " + perr;
                    logMsg(L"php", L"停止 PHP " + v + L" 失败: " + perr);
                }
            }
            if (stopped == 0) { err = failed.empty() ? L"PHP 停止失败" : failed; return false; }
            if (!failed.empty()) logMsg(L"php", L"部分 PHP 版本停止失败 -> " + failed);
            return true;
        }
        default: return false;
    }
}

bool compSwitchVersion(Comp c, const std::wstring& ver, std::wstring& err) {
    // Recursive lock: compStop/compStart below re-acquire it on this thread.
    std::unique_lock<std::recursive_mutex> lk(g_compOpMtx[(int)c], std::try_to_lock);
    if (!lk.owns_lock()) { err = kCompBusyMsg; return false; }
    ComponentStatus st = compStatus(c);
    if (!st.installed) { err = L"组件未安装"; return false; }
    if (st.currentVersion == ver) { err = L"已是当前版本"; return false; }
    // verify new version dir exists
    if (!compVersionUsable(c, ver)) { err = L"版本不可用或目录不存在: " + ver; return false; }

    // Clear stray masters of any version before selecting the target. Without
    // this, a bin-prefix process of the target version is reported as
    // "already running" and the switch keeps its stale config instead of
    // restarting under the managed data prefix.
    if (c == Comp::Nginx) stopOurNginxAll();

    // Stop current
    if (st.running) {
        if (!compStop(c, err)) { err = L"停止旧版本失败: " + err; return false; }
    }

    // Postgresql special: migrate data
    if (c == Comp::Postgresql) {
        std::wstring oldVer = st.currentVersion;
        std::wstring oldData = pgDataDir(c, oldVer);
        std::wstring newData = pgDataDir(c, ver);
        bool oldInit = pgDataInitialized(oldVer);

        // Need old server running to dump
        bool oldWasRunning = pgRunningVer(c, oldVer);
        if (oldInit && !oldWasRunning) {
            iniSet(std::wstring(L"ver.postgresql"), oldVer);
            std::wstring serr;
            if (!compStart(c, serr)) {
                err = L"启动旧版本以备份失败: " + serr;
                return false;
            }
            // poll for readiness instead of a fixed sleep (fast machines are
            // ready sooner; slow ones would otherwise race the dump)
            for (int i = 0; i < 60 && !pgRunningVer(c, oldVer); ++i) Sleep(200);
            if (!pgRunningVer(c, oldVer)) {
                err = L"旧版本启动后未就绪: " + oldVer;
                return false;
            }
        }

        std::wstring backupFile;
        if (oldInit) {
            // backup old database
            backupFile = joinPath(backupDir(),
                L"postgresql-" + oldVer + L"-" + nowStamp() + L".sql");
            std::wstring berr;
            if (!pgBackup(c, backupFile, berr)) {
                err = L"备份旧数据库失败: " + berr;
                return false;
            }
        }

        // stop any running server (old or new)
        if (pgRunningVer(c, oldVer) || pgRunningVer(c, ver)) {
            // ensure ini points to whichever is actually running so compStop targets it
            iniSet(std::wstring(L"ver.postgresql"),
                   pgRunningVer(c, oldVer) ? oldVer : ver);
            std::wstring berr;
            if (!compStop(c, berr)) {
                err = L"停止数据库失败: " + berr;
                return false;
            }
            Sleep(1000);
        }

        // if target data dir already exists (from earlier migration), move it aside
        // so initdb sees a fresh dir; the old copy is preserved as safety
        bool newDataMoved = false;
        std::wstring oldNewData;
        if (dirExists(newData)) {
            oldNewData = newData + L".old-" + nowStamp();
            if (!MoveFileW(newData.c_str(), oldNewData.c_str())) {
                err = L"无法移动旧数据目录（可能被占用）: " + newData;
                return false;
            }
            newDataMoved = true;
        }

        // Any failure after this point must put the previous version back.
        auto rollbackAfterFailure = [&](const std::wstring& reason,
                                        const std::wstring& backupHint,
                                        std::wstring& errOut) {
            std::wstring detail;
            if (pgRunningVer(c, ver)) {
                std::wstring serr;
                if (!compStop(c, serr))
                    detail += L"停止新版本失败: " + serr + L"；";
            }
            if (dirExists(newData)) {
                std::wstring failedDir = newData + L".failed-" + nowStamp();
                if (!MoveFileW(newData.c_str(), failedDir.c_str()))
                    detail += L"保留失败数据目录失败: " + failedDir + L"；";
            }
            if (newDataMoved && dirExists(oldNewData)) {
                if (MoveFileW(oldNewData.c_str(), newData.c_str()))
                    newDataMoved = false;
                else
                    detail += L"恢复原数据目录失败: " + oldNewData + L"；";
            }
            iniSet(std::wstring(L"ver.postgresql"), oldVer);
            if (oldWasRunning && !pgRunningVer(c, oldVer)) {
                std::wstring serr;
                if (!compStart(c, serr))
                    detail += L"重新启动旧版本失败: " + serr + L"；";
            }
            errOut = reason;
            if (!backupHint.empty()) errOut += L"（" + backupHint + L"）";
            if (!detail.empty()) errOut += L"；回滚提示: " + detail;
        };

        // init target with fresh dir
        // (set version first so subsequent compStart targets the new version)
        iniSet(std::wstring(L"ver.postgresql"), ver);
        std::wstring berr;
        if (!pgInit(c, ver, pgUser(), pgPassword(), pgPort(), berr)) {
            rollbackAfterFailure(L"初始化新版本失败: " + berr, L"", err);
            return false;
        }

        // restore backup into new
        if (!backupFile.empty()) {
            if (!compStart(c, berr)) {
                rollbackAfterFailure(L"启动新版本以恢复失败: " + berr, L"", err);
                return false;
            }
            for (int i = 0; i < 60 && !pgRunningVer(c, ver); ++i) Sleep(200);
            if (!pgRunningVer(c, ver)) {
                rollbackAfterFailure(L"新版本启动后未就绪: " + ver, L"", err);
                return false;
            }
            std::wstring psql;
            if (!findExe(Comp::Postgresql, ver, L"psql.exe", psql)) {
                rollbackAfterFailure(L"未找到 psql.exe", L"", err);
                return false;
            }
            // port/user come from settings.ini and land on the command line
            std::wstring port = pgPort();
            std::wstring user = pgUser();
            if (!validPort(port)) {
                rollbackAfterFailure(L"端口号无效: " + port, L"", err);
                return false;
            }
            if (!pgValidIdent(user)) {
                rollbackAfterFailure(L"用户名含非法字符: " + user, L"", err);
                return false;
            }
            std::wstring cmd = L"-h 127.0.0.1 -p " + port + L" -U " + user +
                               L" -d postgres -f \"" + backupFile + L"\"";
            RunResult r = runProcessCapture(psql, cmd, compBinDirVer(c, ver), 120000,
                                            {{L"PGPASSWORD", pgPassword()}});
            if (!r.ok) {
                rollbackAfterFailure(L"恢复备份失败: " + r.output,
                                     L"备份文件: " + backupFile, err);
                return false;
            }
        }
        // The new cluster is up and the dump was replayed: the pre-migration
        // copies and this run's intermediate backups are now surplus. Anything
        // dropped goes to the Recycle Bin, so a bad restore is still undoable.
        pruneStaleDataCopies(Comp::Postgresql);
        pruneOldBackups();
        return true;
    }

    // PHP is the odd one out: every version runs at once, so "switching" must
    // not stop the others. It only records which version new sites default to
    // (and the 切换版本 button doubles as "make this the default"). Handled
    // before the generic path below, which would otherwise stop the old version
    // and start the new one — exactly the behaviour multi-version support
    // exists to avoid.
    if (c == Comp::Php) {
        iniSet(L"ver.php", ver);
        if (!phpStart(ver, err)) {
            // Keep the new default even if this one instance failed: the ini
            // is a preference, and a broken version must not also make every
            // other version unreachable. Say so instead of pretending.
            logMsg(L"php", L"已将默认版本设为 " + ver + L"，但启动失败: " + err);
            err = L"已设为默认版本，但启动失败: " + err;
            return false;
        }
        return true;
    }

    // Other components: just update version and restart
    iniSet(std::wstring(L"ver.") + compName(c), ver);
    if (c == Comp::Nginx) {
        if (!genNginxConfig(ver)) { err = L"生成 nginx 配置失败"; return false; }
        std::wstring tOut;
        if (!nginxTestConfig(ver, tOut)) {
            err = L"nginx -t 校验失败: " + tOut;
            return false;
        }
        std::wstring serr;
        if (!compStart(c, serr)) { err = L"启动失败: " + serr; return false; }
    } else if (c == Comp::Redis) {
        if (!genRedisConfig(ver)) { err = L"生成 redis 配置失败"; return false; }
        std::wstring serr;
        if (!compStart(c, serr)) { err = L"启动失败: " + serr; return false; }
    } else if (c == Comp::Nodejs) {
        // restart pm2 with new node version
        std::wstring serr;
        if (!compStart(c, serr)) { err = L"启动失败: " + serr; return false; }
    } else if (c == Comp::Mysql) {
        // No data migration, on purpose (see the mysql block in manager.h):
        // switching versions only moves ver.mysql to the new version, whose
        // data directory is its own. The old version's data stays where it is
        // for a manual backup / restore round trip.
        if (!genMyConfig(ver)) { err = L"生成 MySQL 配置失败"; return false; }
        std::wstring serr;
        if (!compStart(c, serr)) { err = L"启动失败: " + serr; return false; }
    }
    return true;
}

// ============================ Config generation ============================

static const wchar_t* DEFAULT_NGINX_CONF =
    L"worker_processes  1;\r\n"
    L"error_log  logs/error.log;\r\n"
    L"pid        logs/nginx.pid;\r\n"
    L"\r\n"
    L"events {\r\n"
    L"    worker_connections  1024;\r\n"
    L"}\r\n"
    L"\r\n"
    L"http {\r\n"
    L"    include       \"{{MIME}}\";\r\n"
    L"    default_type  application/octet-stream;\r\n"
    L"    sendfile        on;\r\n"
    L"    keepalive_timeout  65;\r\n"
    L"    access_log logs/access.log;\r\n"
    L"    error_log  logs/error.log;\r\n"
    L"\r\n"
    L"{{DENY_UNKNOWN}}\r\n"
    L"    include vhosts/*.conf;\r\n"
    L"}\r\n";

static const wchar_t* DEFAULT_REDIS_CONF =
    // bind before the rest: without it Redis 5 listens on every interface, and
    // this template ships no requirepass, which is an unauthenticated Redis
    // exposed to the whole LAN. Keep it in sync with etc\redis\redis.conf.tpl.
    L"bind 127.0.0.1\r\n"
    L"port {{PORT}}\r\n"
    L"daemonize no\r\n"
    L"pidfile {{PIDFILE}}\r\n"
    L"logfile {{LOGFILE}}\r\n"
    L"dir {{DIR}}\r\n"
    L"appendonly yes\r\n"
    L"save 900 1\r\n"
    L"save 300 10\r\n"
    L"save 60 10000\r\n";

static const wchar_t* DEFAULT_PG_APPEND =
    L"listen_addresses = '127.0.0.1'\r\n"
    L"port = {{PORT}}\r\n"
    L"max_connections = 100\r\n";

// Keep in sync with etc\mysql\my.ini.tpl. Same layout rationale: loopback
// only, log/pid/data paths resolved at render time, and a conf.d include so
// hand-written settings survive the regeneration.
static const wchar_t* DEFAULT_MY_INI =
    L"[mysqld]\r\n"
    L"basedir = \"{{BASEDIR}}\"\r\n"
    L"datadir = \"{{DATADIR}}\"\r\n"
    L"port = {{PORT}}\r\n"
    L"bind-address = 127.0.0.1\r\n"
    L"log-error = \"{{LOGFILE}}\"\r\n"
    L"pid-file = \"{{PIDFILE}}\"\r\n"
    L"character-set-server = utf8mb4\r\n"
    L"collation-server = utf8mb4_general_ci\r\n"
    L"default_authentication_plugin = mysql_native_password\r\n"
    L"max_connections = 100\r\n"
    L"!includedir \"{{CONFDIR}}\"\r\n";

// Fallback when etc\mysql\my-8.4.ini.tpl is missing. Same shape as
// DEFAULT_MY_INI plus the one line 8.4 cannot start without: the native
// password plugin is OFF by default there. There is deliberately NO
// default_authentication_plugin line: 8.4 removed that variable outright and
// treats it as a fatal unknown variable (this exact line is what aborted both
// --initialize and startup in the 8.4.11 field report).
static const wchar_t* DEFAULT_MY84_INI =
    L"[mysqld]\r\n"
    L"basedir = \"{{BASEDIR}}\"\r\n"
    L"datadir = \"{{DATADIR}}\"\r\n"
    L"port = {{PORT}}\r\n"
    L"bind-address = 127.0.0.1\r\n"
    L"log-error = \"{{LOGFILE}}\"\r\n"
    L"pid-file = \"{{PIDFILE}}\"\r\n"
    L"character-set-server = utf8mb4\r\n"
    L"collation-server = utf8mb4_general_ci\r\n"
    L"mysql_native_password = ON\r\n"
    L"max_connections = 100\r\n"
    L"!includedir \"{{CONFDIR}}\"\r\n";

// The catch-all server blocks that live where the {{DENY_UNKNOWN}} placeholder
// is, i.e. inside http{} and before "include vhosts/*.conf".
//
// blockUnknown = true: every request whose Host / SNI matches no site is
// refused, so a direct-IP visit or a typo'd domain no longer lands on whatever
// happens to be first.
//   - :80  -> a plain HTTP 500.
//   - :443 -> refused during the TLS handshake (ssl_reject_handshake, nginx
//     >= 1.19.4). This is deliberately NOT `return 500` with a certificate:
//     a catch-all presenting a real cert only produces a certificate-mismatch
//     warning in front of the 500, which is worse for a human than a clean
//     handshake failure, and it would hand the block a key to protect.
// blockUnknown = false: the previous behaviour (a localhost-only site), kept as
// the escape hatch — nginx.block_unknown_host in settings.ini turns the whole
// thing off with one ini edit.
//
// Public so the unit tests can assert both renderings.
std::wstring nginxDenyBlock(bool blockUnknown) {
    if (!blockUnknown) {
        return
            L"    # nginx.block_unknown_host = false：只保留本机 localhost 站点。\r\n"
            L"    # 注意 :80 上第一个 server 块仍是隐式兜底，未匹配域名会命中这里。\r\n"
            L"    server {\r\n"
            L"        listen       80;\r\n"
            L"        server_name  localhost;\r\n"
            L"        location / {\r\n"
            L"            root   ../../../www;\r\n"
            L"            index  index.html index.htm;\r\n"
            L"        }\r\n"
            L"    }\r\n";
    }
    return
        L"    # ---- 拒绝 IP 直连与未配置的域名（nginx.block_unknown_host=true）----\r\n"
        L"    server {\r\n"
        L"        listen       80 default_server;\r\n"
        L"        server_name  _;\r\n"
        L"        return 500;\r\n"
        L"    }\r\n"
        L"    server {\r\n"
        L"        listen       443 ssl default_server;\r\n"
        L"        server_name  _;\r\n"
        L"        # 握手阶段就拒绝：不需要证书，也不暴露任何站点信息\r\n"
        L"        ssl_reject_handshake on;\r\n"
        L"    }\r\n";
}

// ---- nginx vhost source ----
// etc\ holds templates only. The per-site vhost files a user creates and edits
// are runtime configuration, so their source of truth now lives under data\
// next to the rest of nginx's state. genNginxConfig copies them into each
// version's runtime prefix (data\nginx\<ver>\conf\vhosts) because the
// "include vhosts/*.conf" in nginx.conf resolves relative to that prefix.
// (Declared in manager.h because prepareRuntimeLayout() needs it early.)
std::wstring nginxVhostSourceDir() {
    return joinPath(compDataDir(Comp::Nginx), L"vhosts");
}

// A site that claims default_server becomes the implicit catch-all for its
// port, which is exactly what this feature removes. It also collides with the
// blocks above ("a duplicate default server for 0.0.0.0:443" and nginx then
// refuses to start). nginx -t only names the port, never the file, so name it.
static void reportVhostDefaultServers() {
    static const wchar_t* kMarker = L"default_server";
    const size_t kLen = wcslen(kMarker);
    std::wstring dir = nginxVhostSourceDir();
    for (auto& f : listFiles(dir, L"conf")) {
        if (f.rfind(L"_template", 0) == 0) continue;
        std::wstring content = readFileText(joinPath(dir, f));
        size_t lineNo = 0;
        size_t pos = 0;
        while (pos <= content.size()) {
            size_t nl = content.find(L'\n', pos);
            bool last = (nl == std::wstring::npos);
            std::wstring line = trimStr(content.substr(pos, last ? std::wstring::npos : nl - pos));
            ++lineNo;
            // Only real directives count. Both HTTPS templates ship a comment
            // naming the keyword, and that comment is copied verbatim into every
            // generated site — so the old substring scan flagged every HTTPS site
            // twice per generation and buried real cases under unactionable noise.
            bool commented = !line.empty() && (line[0] == L'#' || line[0] == L';');
            if (!commented) {
                size_t hash = line.find(L'#');
                std::wstring code = (hash == std::wstring::npos) ? line : line.substr(0, hash);
                size_t at = code.find(kMarker);
                while (at != std::wstring::npos) {
                    // Word boundaries, so "default_servers" cannot trip the check.
                    bool startOk = (at == 0) || iswspace(code[at - 1]) || code[at - 1] == L';';
                    size_t end = at + kLen;
                    bool endOk = (end >= code.size()) || iswspace(code[end]) || code[end] == L';';
                    if (startOk && endOk) {
                        logMsg(L"nginx", std::wstring(L"站点配置 ") + dir + L"\\" + f + L" 第 " +
                                         std::to_wstring(lineNo) + L" 行含 default_server：它会让 IP/未配置"
                                         L"域名命中该站点，并与兜底 server 冲突导致 nginx 启动失败，请删除该关键字");
                        break;
                    }
                    at = code.find(kMarker, at + 1);
                }
            }
            if (last) break;
            pos = nl + 1;
        }
    }
}

static const wchar_t* DEFAULT_VHOST =
    L"server {\r\n"
    L"    listen {{PORT}};\r\n"
    L"    server_name {{DOMAIN}};\r\n"
    L"    root \"{{ROOT}}\";\r\n"
    L"    index index.html index.htm;\r\n"
    L"    location / {\r\n"
    L"        try_files $uri $uri/ @nodejs;\r\n"
    L"    }\r\n"
    L"    location @nodejs {\r\n"
    L"        proxy_pass http://127.0.0.1:{{NODEJS_PORT}};\r\n"
    L"        proxy_set_header Host $host;\r\n"
    L"        proxy_set_header X-Real-IP $remote_addr;\r\n"
    L"        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;\r\n"
    L"        proxy_set_header X-Forwarded-Proto $scheme;\r\n"
    L"    }\r\n"
    L"}\r\n";

static const wchar_t* DEFAULT_VHOST_HTTPS =
    L"server {\r\n"
    L"    listen {{PORT}} ssl;\r\n"
    L"    server_name {{DOMAIN}};\r\n"
    L"    root \"{{ROOT}}\";\r\n"
    L"    index index.html index.htm;\r\n"
    L"    ssl_certificate     \"{{CERT}}\";\r\n"
    L"    ssl_certificate_key \"{{KEY}}\";\r\n"
    L"    ssl_protocols TLSv1.2 TLSv1.3;\r\n"
    L"    location / {\r\n"
    L"        try_files $uri $uri/ @nodejs;\r\n"
    L"    }\r\n"
    L"    location @nodejs {\r\n"
    L"        proxy_pass http://127.0.0.1:{{NODEJS_PORT}};\r\n"
    L"        proxy_set_header Host $host;\r\n"
    L"        proxy_set_header X-Real-IP $remote_addr;\r\n"
    L"        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;\r\n"
    L"        proxy_set_header X-Forwarded-Proto $scheme;\r\n"
    L"    }\r\n"
    L"}\r\n";

bool genNginxConfig(const std::wstring& ver) {
    std::lock_guard<std::mutex> lk(g_genCfgMtx);
    std::wstring prefix = compDataVerDir(Comp::Nginx, ver);
    if (!makeDirs(joinPath(prefix, L"conf"))) return false;
    if (!makeDirs(joinPath(prefix, L"logs"))) return false;
    if (!makeDirs(logsDir())) return false;
    std::wstring vhostDir = joinPath(prefix, L"conf\\vhosts");
    if (!makeDirs(vhostDir)) return false;
    // nginx temp dirs (referenced by relative temp/* paths in default conf)
    if (!makeDirs(joinPath(prefix, L"temp"))) return false;
    for (auto d : {L"client_body_temp", L"proxy_temp", L"fastcgi_temp",
                   L"uwsgi_temp", L"scgi_temp"}) {
        if (!makeDirs(joinPath(prefix, L"temp\\" + std::wstring(d)))) return false;
    }
    // copy mime.types if missing
    std::wstring mimeSrc = joinPath(compBinDirVer(Comp::Nginx, ver), L"conf\\mime.types");
    std::wstring mimeDst = joinPath(prefix, L"conf\\mime.types");
    if (fileExists(mimeSrc) && !fileExists(mimeDst)) copyFileW2(mimeSrc, mimeDst);

    std::wstring tpl = readFileText(joinPath(compEtcDir(Comp::Nginx), L"nginx.conf.tpl"));
    if (tpl.empty()) tpl = DEFAULT_NGINX_CONF;

    // Unknown domains / direct-IP access are refused unless the user turned the
    // block off. Read the toggle the same way every other "true" flag is read.
    bool blockUnknown = lowerStr(iniGet(L"nginx.block_unknown_host", L"true")) != L"false";

    std::map<std::wstring, std::wstring> kv;
    kv[L"PORT"] = nginxPort();
    // nginx runs with -p <data>\nginx\<ver>; use relative paths so the whole
    // folder tree is portable to another machine (mime.types is copied into
    // <prefix>\conf by genNginxConfig above, so it resolves relative to prefix)
    kv[L"WWW_DIR"] = L"../../../www";
    kv[L"MIME"] = L"mime.types";
    kv[L"DENY_UNKNOWN"] = nginxDenyBlock(blockUnknown);
    // upstream blocks for the php versions that run more than one php-cgi. These
    // must be declared once inside http{} — repeating an upstream name in two
    // vhost files is "duplicate upstream" and nginx refuses to start. Versions
    // with a single worker need none: their vhost points straight at the port.
    kv[L"PHP_UPSTREAM"] = phpUpstreamBlock();

    std::wstring conf = renderTemplate(tpl, kv);
    // A template saved before this feature has no {{DENY_UNKNOWN}} placeholder,
    // and the catch-all would then silently never appear — the server would stay
    // wide open with no error anywhere. nginx -t cannot catch that, so say so.
    if (blockUnknown && conf.find(L"default_server") == std::wstring::npos) {
        logMsg(L"nginx", L"etc\\nginx\\nginx.conf.tpl 里没有 {{DENY_UNKNOWN}} 占位符，"
                         L"拒绝 IP 直连/未配置域名的兜底 server 块没有生成，nginx 仍会对"
                         L"未知域名开放。请在该模板的 http { } 内、include vhosts/*.conf 之前"
                         L"加一行 {{DENY_UNKNOWN}}");
    }
    // Same silent-failure trap as {{DENY_UNKNOWN}}: a custom nginx.conf.tpl
    // saved before multi-worker PHP has no {{PHP_UPSTREAM}} line, so a vhost
    // pointing at an upstream name would make nginx refuse to start with an
    // "unknown upstream" error naming the site. Name the cause here instead.
    if (phpUpstreamBlock().find(L"upstream ") != std::wstring::npos &&
        conf.find(L"upstream ") == std::wstring::npos) {
        logMsg(L"nginx", L"PHP 有多进程版本，但 etc\\nginx\\nginx.conf.tpl 里没有 "
                         L"{{PHP_UPSTREAM}} 占位符，upstream 块没有生成，nginx 会因"
                         L"「unknown upstream」而启动失败。请在该模板的 http { } 内、"
                         L"include vhosts/*.conf 之前加一行 {{PHP_UPSTREAM}}");
    }
    reportVhostDefaultServers();
    if (!writeFileText(joinPath(prefix, L"conf\\nginx.conf"), conf)) return false;

    // copy the user's site configs into the runtime prefix. The source of truth
    // is data\nginx\vhosts (etc\ keeps templates only); each nginx version has
    // its own runtime prefix because "include vhosts/*.conf" resolves relative
    // to the -p prefix.
    std::wstring srcVhost = nginxVhostSourceDir();
    if (!makeDirs(srcVhost)) {
        logMsg(L"nginx", L"无法创建站点配置目录: " + srcVhost);
    }
    // clear stale runtime vhosts first
    for (auto& f : listFiles(vhostDir, L"conf")) {
        DeleteFileW(joinPath(vhostDir, f).c_str());
    }
    for (auto& f : listFiles(srcVhost, L"conf")) {
        if (f.rfind(L"_template", 0) == 0) continue;
        if (!copyFileW2(joinPath(srcVhost, f), joinPath(vhostDir, f)))
            logMsg(L"nginx", L"复制站点配置失败: " + f);
    }
    return true;
}

bool genRedisConfig(const std::wstring& ver) {
    std::lock_guard<std::mutex> lk(g_genCfgMtx);
    std::wstring dir = compDataVerDir(Comp::Redis, ver);
    if (!makeDirs(dir)) return false;
    if (!makeDirs(logsDir())) return false;
    std::wstring tpl = readFileText(joinPath(compEtcDir(Comp::Redis), L"redis.conf.tpl"));
    if (tpl.empty()) tpl = DEFAULT_REDIS_CONF;

    std::map<std::wstring, std::wstring> kv;
    kv[L"PORT"] = redisPort();
    // relative to the redis work dir (bin\redis\<ver>) so the folder tree is portable
    kv[L"PIDFILE"] = L"../../../data/redis/" + ver + L"/redis.pid";
    kv[L"LOGFILE"] = L"../../../logs/redis-" + ver + L".log";
    kv[L"DIR"] = L"../../../data/redis/" + ver;

    std::wstring conf = renderTemplate(tpl, kv);
    return writeFileText(joinPath(dir, L"redis.conf"), conf);
}

bool genPgConfig(const std::wstring& ver, const std::wstring& dataDir) {
    (void)ver;   // template only needs dataDir; keep the signature uniform with genNginxConfig
    std::lock_guard<std::mutex> lk(g_genCfgMtx);
    std::wstring tpl = readFileText(joinPath(compEtcDir(Comp::Postgresql), L"postgresql.conf.append"));
    if (tpl.empty()) tpl = DEFAULT_PG_APPEND;
    std::map<std::wstring, std::wstring> kv;
    kv[L"PORT"] = pgPort();
    std::wstring append = renderTemplate(tpl, kv);
    // Append to generated postgresql.conf (later values win in PG)
    std::wstring confPath = joinPath(dataDir, L"postgresql.conf");
    std::wstring existing = readFileText(confPath);
    existing += L"\r\n" + append;
    return writeFileText(confPath, existing);
}

std::wstring myIniTemplateFor(const std::wstring& ver) {
    // "8.4." with the dot: a bare "8.4" prefix would also match an 8.0-branch
    // "8.40" directory. A bare "8.4" (no patch) is treated as the 8.4 branch.
    if (ver == L"8.4" || ver.rfind(L"8.4.", 0) == 0) return L"my-8.4.ini.tpl";
    return L"my.ini.tpl";
}

// Render data\mysql\<ver>\my.ini from the version's template (see
// myIniTemplateFor). Called on every
// start, like genRedisConfig: the port only reaches the server through this
// render, so a settings.ini change takes effect on the next restart. The
// file it overwrites is NOT the hand-editable surface — the template ends in
// an !includedir line, and everything under data\mysql\<ver>\conf.d\ is the
// user's own and survives every regeneration.
bool genMyConfig(const std::wstring& ver) {
    std::lock_guard<std::mutex> lk(g_genCfgMtx);
    std::wstring port = mysqlPort();
    if (!validPort(port)) {
        // Writing a broken ini would fail later with a confusing mysqld
        // message; refusing here names the actual key in the log.
        logMsg(L"mysql", L"端口号无效，未生成 my.ini: mysql.port = " + port +
                         L"（应为 1-65535）");
        return false;
    }
    std::wstring dir = compDataVerDir(Comp::Mysql, ver);
    if (!makeDirs(dir)) return false;
    std::wstring confDir = joinPath(dir, L"conf.d");
    // Create the include target: mysqld only logs a warning for a missing
    // !includedir, and a user's .cnf dropped in later would silently do
    // nothing until the directory exists on the next start.
    if (!makeDirs(confDir)) return false;
    if (!makeDirs(logsDir())) return false;
    std::wstring tplName = myIniTemplateFor(ver);
    std::wstring tpl = readFileText(joinPath(compEtcDir(Comp::Mysql), tplName));
    if (tpl.empty()) tpl = tplName == L"my-8.4.ini.tpl" ? DEFAULT_MY84_INI : DEFAULT_MY_INI;

    std::map<std::wstring, std::wstring> kv;
    // Forward slashes inside the option file: that is what the official MySQL
    // installer writes, and mysqld accepts both. The template quotes every
    // value so a path with a space survives.
    kv[L"BASEDIR"] = toForward(compBinDirVer(Comp::Mysql, ver));
    kv[L"DATADIR"] = toForward(joinPath(dir, L"data"));
    kv[L"PORT"] = port;
    kv[L"LOGFILE"] = toForward(joinPath(logsDir(), L"mysql-" + ver + L".log"));
    kv[L"PIDFILE"] = toForward(joinPath(dir, L"mysqld.pid"));
    kv[L"CONFDIR"] = toForward(confDir);

    std::wstring ini = renderTemplate(tpl, kv);
    return writeFileText(joinPath(dir, L"my.ini"), ini);
}

// ============================ Pg connection settings ============================

std::wstring pgUser()     { return iniGet(L"pg.user", L"postgres"); }

// Store the password encrypted and drop any plaintext copy. If DPAPI fails
// (rare), keep the plaintext path so the manager still works.
static void pgStorePassword(const std::wstring& password) {
    std::wstring enc = dpProtect(password);
    if (!enc.empty()) {
        iniSet(L"pg.password.enc", enc);
        iniDelete(L"pg.password");
    } else {
        iniSet(L"pg.password", password);
    }
}

// Password is stored DPAPI-encrypted under pg.password.enc. pg.password is the
// legacy plaintext key: it is still read for installs created before the
// encryption change, but is migrated to the encrypted key on first read — the
// old code only migrated when the user re-initialised the cluster or changed
// the password, so an existing settings.ini kept the secret in cleartext
// forever.
std::wstring pgPassword() {
    std::wstring enc = iniGet(L"pg.password.enc", L"");
    if (!enc.empty()) {
        std::wstring p = dpUnprotect(enc);
        if (!p.empty()) return p;
    }
    std::wstring plain = iniGet(L"pg.password", L"");
    if (!plain.empty()) {
        pgStorePassword(plain);   // writes .enc and deletes the plaintext key
        return plain;
    }
    return L"postgres";
}
std::wstring pgPort()     { return iniGet(L"pg.port", L"5432"); }
std::wstring nginxPort()  { return iniGet(L"nginx.port", L"80"); }
std::wstring redisPort()  { return iniGet(L"redis.port", L"6379"); }
std::wstring nodejsPort() { return iniGet(L"nodejs.port", L"3000"); }

// ============================ nginx ============================

bool nginxTestConfig(const std::wstring& ver, std::wstring& out) {
    std::wstring exe;
    if (!findExe(Comp::Nginx, ver, L"nginx.exe", exe)) { out = L"未找到 nginx.exe"; return false; }
    std::wstring prefix = compDataVerDir(Comp::Nginx, ver);
    // Pass the conf as an absolute path so nginx doesn't try to resolve it
    // relative to the prefix (newer nginx versions reject the joined path
    // in some setups, e.g. when the prefix contains a forward-slash
    // segment the parser doesn't recognize).
    std::wstring conf = joinPath(prefix, L"conf\\nginx.conf");
    std::wstring prefixArg = toForward(prefix);
    RunResult r = runProcessCapture(exe,
        L"-t -p \"" + prefixArg + L"\" -c \"" + toForward(conf) + L"\"",
        prefix, 15000);
    out = r.output;
    return r.ok;
}

bool nginxReload(std::wstring& err) {
    ComponentStatus st = compStatus(Comp::Nginx);
    if (!st.installed) { err = L"nginx 未安装"; return false; }
    if (!nginxRunningVer(st.currentVersion, /*repairPidFile=*/true)) {
        // not running - just regenerate config
        if (!genNginxConfig(st.currentVersion)) { err = L"生成配置失败"; return false; }
        std::wstring tOut;
        if (!nginxTestConfig(st.currentVersion, tOut)) { err = L"nginx -t 失败: " + tOut; return false; }
        return true;
    }
    std::wstring exe;
    if (!findExe(Comp::Nginx, st.currentVersion, L"nginx.exe", exe)) { err = L"未找到 nginx.exe"; return false; }
    std::wstring prefix = compDataVerDir(Comp::Nginx, st.currentVersion);
    if (!genNginxConfig(st.currentVersion)) { err = L"生成配置失败"; return false; }
    RunResult r = runProcessCapture(exe, L"-s reload -p \"" + toForward(prefix) + L"\"", prefix, 10000);
    if (!r.ok) err = r.output;
    return r.ok;
}

// Every port a vhost file listens on. An HTTPS site has two server blocks (the
// :80 redirect plus the TLS one), so reading only the first "listen" made every
// HTTPS site look like a plain :80 site: a real 443 collision went unnoticed,
// while two coexisting :80 sites looked like a conflict.
static std::vector<std::wstring> vhostPorts(const std::wstring& content) {
    std::vector<std::wstring> ports;
    size_t pos = 0;
    while ((pos = content.find(L"listen", pos)) != std::wstring::npos) {
        if (pos > 0 && (iswalnum(content[pos - 1]) || content[pos - 1] == L'_')) {
            pos += 6;                                    // part of a longer word
            continue;
        }
        size_t e = content.find(L";", pos);
        if (e == std::wstring::npos) break;
        // "80", "443 ssl", "80 default_server", "[::]:443" -> bare port number
        std::wstringstream ss(trimStr(content.substr(pos + 6, e - pos - 6)));
        std::wstring tok;
        if (ss >> tok) {
            size_t br = tok.rfind(L']');
            if (br != std::wstring::npos) tok = tok.substr(br + 1);
            size_t colon = tok.rfind(L':');
            if (colon != std::wstring::npos) tok = tok.substr(colon + 1);
            tok = trimStr(tok);
            if (!tok.empty() && tok.find_first_not_of(L"0123456789") == std::wstring::npos &&
                std::find(ports.begin(), ports.end(), tok) == ports.end())
                ports.push_back(tok);
        }
        pos = e + 1;
    }
    return ports;
}

std::vector<VHost> nginxListVHosts() {
    std::vector<VHost> result;
    std::wstring dir = nginxVhostSourceDir();
    for (auto& f : listFiles(dir, L"conf")) {
        // Any _template* file is a template, not a site. Matching the exact two
        // names let the php variants show up as sites called "_template_php".
        if (f.rfind(L"_template", 0) == 0) continue;
        VHost v;
        v.name = f.substr(0, f.size() - 5); // strip .conf
        std::wstring content = readFileText(joinPath(dir, f));
        // A fastcgi_pass makes it a PHP site. What follows is either a bare
        // address (single php-cgi) or an upstream name (a pool), so the
        // recorded target is kept as written rather than parsed into a port.
        size_t fp = content.find(L"fastcgi_pass");
        if (fp != std::wstring::npos) {
            v.kind = SiteKind::Php;
            size_t b = content.find_first_of(L" \t\r\n", fp + 12);
            size_t e = content.find(L";", fp);
            if (b != std::wstring::npos && e != std::wstring::npos && b < e)
                v.phpTarget = trimStr(content.substr(b, e - b));
        }
        // parse server_name, listen, root
        size_t p1 = content.find(L"server_name");
        if (p1 != std::wstring::npos) {
            size_t b = content.find(L" ", p1 + 11);
            size_t e = content.find(L";", p1);
            if (b != std::wstring::npos && e != std::wstring::npos && b < e)
                v.domain = trimStr(content.substr(b + 1, e - b - 1));
        }
        v.ports = vhostPorts(content);
        for (size_t i = 0; i < v.ports.size(); ++i) {
            if (i) v.port += L",";
            v.port += v.ports[i];
        }
        p1 = content.find(L"root");
        if (p1 != std::wstring::npos) {
            // "root" also occurs inside "document_root" / "$root"; only a
            // standalone directive counts.
            if (p1 > 0 && !iswspace(content[p1 - 1])) p1 = content.find(L"root", p1 + 1);
        }
        if (p1 != std::wstring::npos) {
            size_t b = content.find(L" ", p1 + 4);
            size_t e = content.find(L";", p1);
            if (b != std::wstring::npos && e != std::wstring::npos && b < e)
                v.root = trimStr(content.substr(b + 1, e - b - 1));
            if (v.root.size() >= 2 && v.root.front() == L'"' && v.root.back() == L'"')
                v.root = v.root.substr(1, v.root.size() - 2);
        }
        result.push_back(v);
    }
    return result;
}

bool nginxAddVHostEx(const std::wstring& name, const std::wstring& domain,
                     const std::wstring& port, bool ssl,
                     const std::wstring& certPath, const std::wstring& keyPath,
                     const std::wstring& root,
                     SiteKind kind, const std::wstring& phpVer,
                     std::wstring& err) {
    if (name.empty() || domain.empty()) { err = L"站点名和域名不能为空"; return false; }
    // _template* files are reserved for config templates, so a site name must
    // not collide with that convention (previously _foo was written but never
    // copied into the runtime vhost dir, i.e. silently disabled).
    if (name[0] == L'_') {
        err = L"站点名不能以下划线开头";
        return false;
    }
    // validate name (no path chars)
    if (name.find_first_of(L"\\/:. *?\"<>|") != std::wstring::npos) {
        err = L"站点名含非法字符"; return false;
    }
    if (domain.size() > 253) {
        err = L"域名过长";
        return false;
    }
    for (wchar_t c : domain) {
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                  (c >= L'0' && c <= L'9') || c == L'.' || c == L'-' ||
                  c == L'_' || c == L'*';
        if (!ok) {
            err = L"域名含非法字符（只允许字母、数字、. - _ *）";
            return false;
        }
    }
    if (ssl) {
        if (certPath.empty() || keyPath.empty()) { err = L"HTTPS 站点需要提供证书和 key 文件"; return false; }
        if (!fileExists(certPath)) { err = L"证书文件不存在: " + certPath; return false; }
        if (!fileExists(keyPath)) { err = L"key 文件不存在: " + keyPath; return false; }
    }
    // Validate the listen port before it lands in the generated config. It used
    // to be written verbatim into "listen <port>;", so a stray character made
    // nginx -t fail *after* the file was already on disk (see the rollback
    // below).
    std::wstring effPort = port.empty() ? nginxPort() : port;
    if (!validPort(effPort)) {
        err = L"端口号无效（应为 1-65535 的数字）: " + port;
        return false;
    }
    // Conflict check. Sharing a listen port is legal in nginx as long as the
    // server_name differs - that is exactly the multi-domain layout the
    // catch-all blocks exist for. Only the same domain on the same port is a
    // real conflict; a bare shared port deserves a note, not a refusal. The old
    // check compared one port per file, so it both missed genuine 443 clashes
    // and rejected two :80 sites that nginx would have served happily.
    ComponentStatus st = compStatus(Comp::Nginx);
    if (st.installed) {
        // An HTTPS site is two server blocks: a :80 redirect plus the TLS one.
        // Checking only the form port let "existing HTTP :80 site" + "new HTTPS
        // :443 site" through for the same domain, leaving two :80 blocks with the
        // same server_name — nginx -t is happy and which one answers depends on
        // file order. So the new site's port set is {effPort} plus 80 for HTTPS.
        std::vector<std::wstring> wantPorts = {effPort};
        if (ssl && effPort != L"80") wantPorts.push_back(L"80");
        for (auto& v : nginxListVHosts()) {
            if (v.name == name) continue;
            bool sameDomain = (lowerStr(v.domain) == lowerStr(domain));
            for (const std::wstring& wp : wantPorts) {
                if (std::find(v.ports.begin(), v.ports.end(), wp) == v.ports.end()) continue;
                if (sameDomain) {
                    err = L"域名 " + domain + L" 与站点 " + v.name + L" 冲突：两者都监听 " + wp;
                    return false;
                }
                logMsg(L"nginx", L"站点 " + name + L" 与 " + v.name + L" 共用端口 " + wp +
                                 L"（域名不同，nginx 可正常区分）");
            }
        }
    }
    std::wstring vhostDir = nginxVhostSourceDir();
    if (!makeDirs(vhostDir)) { err = L"无法创建 vhosts 目录"; return false; }

    // site root: user-provided path, or the app-managed www\<name>
    bool appManaged = root.empty();
    std::wstring siteRoot = appManaged ? joinPath(wwwDir(), name) : root;
    if (siteRoot.empty()) { err = L"站点根目录为空"; return false; }
    // user-provided root must already exist; the app-managed one is created below
    if (!appManaged && !dirExists(siteRoot)) { err = L"根目录不存在: " + siteRoot; return false; }

    std::map<std::wstring, std::wstring> kv;
    kv[L"PORT"] = effPort;
    kv[L"DOMAIN"] = domain;
    // app-managed roots use a relative path (portable); user-picked roots stay absolute
    kv[L"ROOT"] = appManaged ? (L"../../../www/" + name) : toForward(siteRoot);
    kv[L"NODEJS_PORT"] = nodejsPort();
    if (ssl) {
        kv[L"CERT"] = toForward(certPath);
        kv[L"KEY"] = toForward(keyPath);
    }

    // Templates live in etc\nginx\vhosts\ (shipped, read-only); data\nginx\vhosts\
    // holds the per-site files only. Reading from the data dir — as this did
    // before v1.5.3 was finished — always missed, so every site was rendered
    // from DEFAULT_VHOST and user edits to _template*.conf were silently
    // ignored. The built-in HTTPS fallback is also missing the :80 -> :443
    // redirect block the shipped template has, so that fallback was wrong too.
    bool isPhp = (kind == SiteKind::Php);
    std::wstring tplName = isPhp ? (ssl ? L"_template_php_https.conf" : L"_template_php.conf")
                                  : (ssl ? L"_template_https.conf" : L"_template.conf");
    std::wstring tpl = readFileText(joinPath(joinPath(compEtcDir(Comp::Nginx), L"vhosts"), tplName));
    if (tpl.empty()) {
        if (isPhp) {
            err = L"未找到 PHP 站点模板 etc\\nginx\\vhosts\\" + tplName;
            return false;
        }
        logMsg(L"nginx", L"未找到模板 etc\\nginx\\vhosts\\" + tplName + L"，改用内置默认配置");
        tpl = ssl ? DEFAULT_VHOST_HTTPS : DEFAULT_VHOST;
    }
    if (isPhp) {
        // A php site is only useful if its php-cgi answers. Refuse up front
        // rather than writing a config that fails every request with 502.
        std::wstring useVer = phpVer.empty() ? iniGet(L"ver.php", L"") : phpVer;
        if (useVer.empty() || !compVersionUsable(Comp::Php, useVer)) {
            err = L"PHP 站点需要指定一个已安装的 PHP 版本";
            return false;
        }
        std::wstring fcgPort = phpPortFor(useVer);
        if (fcgPort.empty() || !phpRunning(useVer)) {
            err = L"PHP " + useVer + L" 未运行，无法作为站点后端；请先在 PHP 页签启动它";
            return false;
        }
        // A single-worker version is addressed directly; a pool goes through an
        // nginx upstream (declared once in nginx.conf.tpl via {{PHP_UPSTREAM}}),
        // because two vhosts each declaring the same upstream is a fatal
        // "duplicate upstream" for nginx.
        kv[L"PHP_TARGET"] = phpFastcgiTarget(useVer);
    }
    std::wstring conf = renderTemplate(tpl, kv);

    std::wstring file = joinPath(vhostDir, name + L".conf");
    if (!writeFileText(file, conf)) { err = L"写入站点配置失败"; return false; }

    bool createdSiteRoot = false;
    bool createdIndex = false;
    if (appManaged) {
        // app-managed site: create default page + ssl folder for certificates
        createdSiteRoot = !dirExists(siteRoot);
        makeDirs(siteRoot);
        makeDirs(joinPath(siteRoot, L"ssl"));
        std::wstring idx = joinPath(siteRoot, L"index.html");
        if (!fileExists(idx)) {
            createdIndex = writeFileText(idx, L"<html><head><title>" + name + L"</title></head><body><h1>" + name + L"</h1></body></html>");
        }
    }

    // A failure from here on must not leave the site config behind:
    // genNginxConfig() copies every data\nginx\vhosts\*.conf into the runtime
    // prefix on each start, so one file that fails "nginx -t" would make every
    // later start / reload / version switch fail too, with no hint about which
    // site is broken.
    if (!nginxReload(err)) {
        std::wstring reason = err;
        DeleteFileW(file.c_str());
        // Undo the site directory as well — but only the pieces this call
        // created, and only if they are empty: RemoveDirectoryW refuses a
        // non-empty directory, so a www\<name> that already holds the user's
        // files is never touched.
        if (appManaged) {
            if (createdIndex) DeleteFileW(joinPath(siteRoot, L"index.html").c_str());
            if (createdSiteRoot) {
                RemoveDirectoryW(joinPath(siteRoot, L"ssl").c_str());
                RemoveDirectoryW(siteRoot.c_str());
            }
        }
        ComponentStatus now = compStatus(Comp::Nginx);
        if (now.installed) genNginxConfig(now.currentVersion);   // drop it from the runtime prefix
        err = L"站点配置未通过 nginx 校验，已回滚: " + reason;
        return false;
    }
    return true;
}

bool nginxAddVHost(const std::wstring& name, const std::wstring& domain,
                   const std::wstring& port, std::wstring& err) {
    return nginxAddVHostEx(name, domain, port, false, L"", L"", L"",
                           SiteKind::Node, L"", err);
}

bool nginxRemoveVHost(const std::wstring& name, std::wstring& err) {
    if (name.empty()) { err = L"站点名为空"; return false; }
    // Same name rules as add: reject path characters so a crafted name can
    // never point the delete outside data\nginx\vhosts.
    if (name[0] == L'_' || name.find_first_of(L"\\/:. *?\"<>|") != std::wstring::npos) {
        err = L"站点名含非法字符"; return false;
    }
    std::wstring file = joinPath(nginxVhostSourceDir(), name + L".conf");
    if (!fileExists(file)) { err = L"站点不存在: " + name; return false; }
    if (!DeleteFileW(file.c_str())) { err = L"删除文件失败"; return false; }
    if (!nginxReload(err)) return false;
    return true;
}

// ============================ postgresql ============================

// ---- SQL / command-line safety helpers ----
// Usernames and passwords come straight from the pg page's edit boxes. They
// used to be concatenated into the psql command line verbatim, so a password
// like  a'; DROP DATABASE appdb; --  executed arbitrary SQL. Two measures:
//
//   1. Identifiers and the port are whitelisted. They also land on the psql
//      command line (-U, -p), where a space or quote would either split into
//      extra arguments or corrupt the quoting.
//   2. The statement itself is written to a temporary .sql file and run with
//      -f. That removes the command line from the picture entirely: the only
//      escaping left is PostgreSQL's own literal/identifier rules, which are
//      simple and handled here.

static bool pgValidIdent(const std::wstring& s) {
    if (s.empty() || s.size() > 63) return false;
    auto isStart = [](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'_';
    };
    auto isCont = [&](wchar_t c) {
        return isStart(c) || (c >= L'0' && c <= L'9') || c == L'$';
    };
    if (!isStart(s[0])) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (!isCont(s[i])) return false;
    }
    return true;
}

static bool validPort(const std::wstring& s) {
    if (s.empty() || s.size() > 5) return false;
    long v = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        v = v * 10 + (c - L'0');
    }
    return v > 0 && v <= 65535;
}

// Wrap as a PostgreSQL string literal. While standard_conforming_strings is
// on (the default since 9.1, and what initdb sets here) doubling the single
// quote is the only transformation needed; backslashes are ordinary chars.
static std::wstring pgEscapeLiteral(const std::wstring& s) {
    std::wstring out = L"'";
    for (wchar_t c : s) {
        if (c == L'\'') out += L"''";
        else out += c;
    }
    out += L'\'';
    return out;
}

// Bare when already a plain identifier, otherwise double-quoted with
// embedded quotes doubled. This keeps non-ASCII names (e.g. 张三) usable.
static std::wstring pgEscapeIdent(const std::wstring& s) {
    if (pgValidIdent(s)) return s;
    std::wstring out = L"\"";
    for (wchar_t c : s) {
        if (c == L'"') out += L"\"\"";
        else out += c;
    }
    out += L'"';
    return out;
}

// Ask Windows for a brand-new empty temp file instead of deriving one from
// seconds + PID. The old scheme let two concurrent PG operations in the same
// second (e.g. the user-list refresh plus a password change) collide on the
// same .sql/.tmp path.
static bool makeTempFile(const std::wstring& prefix, std::wstring& path) {
    wchar_t tmpDir[MAX_PATH], name[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, tmpDir)) return false;
    if (!GetTempFileNameW(tmpDir, prefix.c_str(), 0, name)) return false;
    path = name;
    return true;
}

// Run `sql` against the running server through a temp file. extraArgs are
// inserted verbatim before -f (caller-owned literals such as "-t -A").
// On failure returns false with out.output holding the reason.
static bool pgRunSql(Comp c, const std::wstring& ver, const std::wstring& extraArgs,
                     const std::wstring& sql, RunResult& out) {
    out = RunResult();
    std::wstring ver2 = ver.empty() ? iniGet(L"ver.postgresql", L"") : ver;
    if (ver2.empty()) { out.output = L"未选择 PostgreSQL 版本"; return false; }

    std::wstring port = pgPort();
    std::wstring user = pgUser();
    if (!validPort(port)) { out.output = L"端口号无效: " + port; return false; }
    if (!pgValidIdent(user)) {
        out.output = L"用户名含非法字符（只允许字母、数字、下划线）: " + user;
        return false;
    }
    std::wstring psql;
    if (!findExe(Comp::Postgresql, ver2, L"psql.exe", psql)) {
        out.output = L"未找到 psql.exe";
        return false;
    }

    std::wstring sqlFile;
    if (!makeTempFile(L"lnp", sqlFile)) {
        out.output = L"无法创建临时 SQL 文件";
        return false;
    }
    // Pin the encoding: writeFileText emits UTF-8, but psql would otherwise
    // decode the file with the OS ANSI code page and mangle non-ASCII names.
    std::wstring content = L"\\encoding UTF8\r\n" + sql + L"\r\n";
    if (!writeFileText(sqlFile, content)) {
        out.output = L"无法写入临时 SQL 文件: " + sqlFile;
        DeleteFileW(sqlFile.c_str());
        return false;
    }

    std::wstring cmd = L"-h 127.0.0.1 -p " + port + L" -U " + user +
                       L" -d postgres -v ON_ERROR_STOP=1";
    if (!extraArgs.empty()) cmd += L" " + extraArgs;
    cmd += L" -f \"" + sqlFile + L"\"";

    RunResult r = runProcessCapture(psql, cmd, compBinDirVer(c, ver2),
                                    15000, {{L"PGPASSWORD", pgPassword()}});
    DeleteFileW(sqlFile.c_str());
    if (!r.ok) {
        out.output = r.output.empty() ? L"SQL 执行失败" : r.output;
        return false;
    }
    out = r;
    return true;
}

// ============================ Restore ============================

// The backup folder is shared by every database component, so each restore
// dialog lists only the dumps it can replay. Every dump both tools write is
// named "<component>-<version>-<stamp>.sql", so a name prefix is the filter.
// Newest first, by file mtime rather than by name: a name sort would mix
// versions ("postgresql-18-..." sorts above every "postgresql-17-..."
// regardless of date).
static std::vector<std::wstring> listBackupsByPrefix(const wchar_t* const* prefixes,
                                                     int n) {
    std::vector<std::wstring> files;
    for (const auto& f : listFiles(backupDir(), L"sql")) {
        for (int i = 0; i < n; ++i) {
            if (f.rfind(prefixes[i], 0) == 0) { files.push_back(f); break; }
        }
    }
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
        HANDLE ha = CreateFileW(joinPath(backupDir(), a).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE hb = CreateFileW(joinPath(backupDir(), b).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        FILETIME fa = {}, fb = {};
        if (ha) GetFileTime(ha, nullptr, nullptr, &fa);
        if (hb) GetFileTime(hb, nullptr, nullptr, &fb);
        if (ha) CloseHandle(ha);
        if (hb) CloseHandle(hb);
        if (fa.dwHighDateTime != fb.dwHighDateTime) return fa.dwHighDateTime > fb.dwHighDateTime;
        if (fa.dwLowDateTime  != fb.dwLowDateTime)  return fa.dwLowDateTime  > fb.dwLowDateTime;
        return a > b;
    });
    return files;
}

std::vector<std::wstring> pgListBackups() {
    static const wchar_t* kPrefixes[] = { L"postgresql-" };
    return listBackupsByPrefix(kPrefixes, 1);
}

std::vector<std::wstring> myListBackups() {
    static const wchar_t* kPrefixes[] = { L"mysql-" };
    return listBackupsByPrefix(kPrefixes, 1);
}

bool pgRestoreOutputOk(const std::wstring& output, std::wstring& firstRealError) {
    firstRealError.clear();
    std::vector<std::wstring> lines;
    std::wstringstream ss(output);
    std::wstring line;
    while (std::getline(ss, line)) lines.push_back(trimStr(line));

    // A pg_dumpall dump re-creates its roles and databases with plain CREATE,
    // so a replay always collides with whatever already exists. The bootstrap
    // superuser is named in the dump and exists in EVERY cluster, even one
    // initdb just created — so the collision is expected, not a failed restore.
    //
    // Judge it on the SQLSTATE (duplicate_object = 42710) plus the offending
    // statement keyword. Both are locale-independent, so this stays correct even
    // if someone sets lc_messages to a non-English language — matching on the
    // words "role"/"database" would silently pass everything through then.
    auto createsRoleOrDb = [](const std::wstring& line) {
        std::wstring u = lowerStr(line);
        size_t pos = u.find(L"line ");
        if (pos == std::wstring::npos) return false;
        return u.find(L"create role") != std::wstring::npos ||
               u.find(L"create database") != std::wstring::npos;
    };
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind(L"ERROR:", 0) != 0) continue;
        bool tolerated = false;
        // Primary test: the state code plus the statement that produced it. Both
        // are locale-independent.
        if (lines[i].find(L"42710:") != std::wstring::npos) {
            for (size_t j = i; j < lines.size() && j <= i + 3; ++j) {
                if (createsRoleOrDb(lines[j])) { tolerated = true; break; }
            }
        }
        // Fallback for a server that does not echo the state code. A duplicate
        // *table* must not pass here: it means the dump is being merged into a
        // cluster that still holds that data.
        if (!tolerated) {
            std::wstring low = lowerStr(lines[i]);
            if (low.find(L"already exists") != std::wstring::npos &&
                (low.find(L"role") != std::wstring::npos ||
                 low.find(L"database") != std::wstring::npos))
                tolerated = true;
        }
        if (!tolerated && firstRealError.empty()) firstRealError = lines[i];
    }
    return firstRealError.empty();
}

// Put the pre-restore cluster back. The half-restored directory is moved aside
// rather than deleted, so a failed attempt costs disk space, not data.
static void rollbackRestore(const std::wstring& ver, const std::wstring& aside, std::wstring& err) {
    if (aside.empty()) return;   // nothing was moved aside -> nothing to undo
    std::wstring dataDir = pgDataDir(Comp::Postgresql, ver);
    std::wstring e;
    if (pgRunningVer(Comp::Postgresql, ver)) compStop(Comp::Postgresql, e);
    if (dirExists(dataDir)) {
        std::wstring failed = dataDir + L".failed-" + nowStamp();
        MoveFileW(dataDir.c_str(), failed.c_str());
    }
    if (dirExists(aside) && MoveFileW(aside.c_str(), dataDir.c_str())) {
        compStart(Comp::Postgresql, e);
        err += L"；已回滚到还原前的数据目录并重新启动";
    } else {
        err += L"；回滚失败，原数据目录仍在 " + aside;
    }
}

bool pgRestoreBackup(Comp c, const std::wstring& backupFile, bool reinit, std::wstring& err) {
    std::unique_lock<std::recursive_mutex> lk(g_compOpMtx[(int)c], std::try_to_lock);
    if (!lk.owns_lock()) { err = kCompBusyMsg; return false; }

    if (backupFile.empty() || !fileExists(backupFile)) { err = L"备份文件不存在"; return false; }
    std::wstring ver = iniGet(L"ver.postgresql", L"");
    if (ver.empty()) { err = L"未选择 PostgreSQL 版本"; return false; }
    if (!validPort(pgPort())) { err = L"端口号无效: " + pgPort(); return false; }
    if (!pgValidIdent(pgUser())) { err = L"用户名含非法字符: " + pgUser(); return false; }

    std::wstring dataDir = pgDataDir(c, ver);
    std::wstring aside;                       // previous cluster, preserved
    if (reinit) {
        if (pgRunningVer(c, ver) && !compStop(c, err)) { err = L"停止数据库失败: " + err; return false; }
        if (pgDataInitialized(ver)) {
            aside = dataDir + L".before-restore-" + nowStamp();
            if (!MoveFileW(dataDir.c_str(), aside.c_str())) {
                err = L"无法移走当前数据目录（可能仍被占用）: " + dataDir;
                return false;
            }
            logMsg(L"pg", L"还原前已移走原数据目录: " + aside);
        }
        // Why a rebuild is required rather than "just drop the databases": a
        // pg_dumpall dump re-creates its roles with plain CREATE ROLE, and the
        // bootstrap superuser is named in it, so replaying into a live cluster
        // collides no matter how many databases were dropped.
        if (!pgInit(c, ver, pgUser(), pgPassword(), pgPort(), err)) {
            rollbackRestore(ver, aside, err);
            return false;
        }
    } else if (!pgRunningVer(c, ver)) {
        err = L"PostgreSQL 未运行。请先启动，或勾选「还原前初始化」";
        return false;
    }

    // Only start what is not up yet. In the non-reinit path the server is by
    // definition already running, and compStart() answers 已在运行 and returns
    // false — calling it unconditionally made every plain restore fail with a
    // message that says nothing about the restore.
    if (!pgRunningVer(c, ver)) {
        if (!compStart(c, err)) { rollbackRestore(ver, aside, err); return false; }
        for (int i = 0; i < 60 && !pgRunningVer(c, ver); ++i) Sleep(200);
        if (!pgRunningVer(c, ver)) {
            err = L"数据库启动后未就绪: " + ver;
            rollbackRestore(ver, aside, err);
            return false;
        }
    }

    std::wstring psql;
    if (!findExe(c, ver, L"psql.exe", psql)) {
        err = L"未找到 psql.exe";
        rollbackRestore(ver, aside, err);
        return false;
    }
    // VERBOSITY=verbose makes every error carry its SQLSTATE and the failing
    // statement — that is what pgRestoreOutputOk() judges on, and it stays correct
    // whatever lc_messages is set to. ON_ERROR_STOP is deliberately absent: the
    // dump trips over the bootstrap superuser, and aborting on the first
    // statement would restore nothing.
    std::wstring cmd = L"-h 127.0.0.1 -p " + pgPort() + L" -U " + pgUser() +
                       L" -d postgres -v VERBOSITY=verbose -f \"" + backupFile + L"\"";
    RunResult r = runProcessCapture(psql, cmd, compBinDirVer(c, ver), 1800000,
                                    {{L"PGPASSWORD", pgPassword()}});
    std::wstring realErr;
    if (!pgRestoreOutputOk(r.output, realErr)) {
        err = realErr.empty()
                  ? (r.output.empty() ? L"psql 执行失败" : r.output)
                  : (L"还原过程中出错: " + realErr);
        rollbackRestore(ver, aside, err);
        return false;
    }
    logMsg(L"pg", L"还原完成: " + backupFile);
    err = L"还原完成";
    if (!aside.empty())
        err += L"；还原前的数据目录保留在 " + aside + L"，确认数据无误后可删除";
    return true;
}

bool pgDataInitialized(const std::wstring& ver) {
    return fileExists(joinPath(pgDataDir(Comp::Postgresql, ver), L"PG_VERSION"));
}

bool pgInit(Comp c, const std::wstring& ver, const std::wstring& user,
            const std::wstring& password, const std::wstring& port, std::wstring& err) {
    // Validate before touching the disk: both values end up on the initdb
    // command line, so anything but a plain identifier / plain number would
    // either be rejected by initdb or split into bogus arguments.
    if (!pgValidIdent(user)) {
        err = L"用户名只能包含字母、数字、下划线、$，且以字母或下划线开头";
        return false;
    }
    std::wstring effPort = port.empty() ? L"5432" : port;
    if (!validPort(effPort)) { err = L"端口号无效（应为 1-65535）: " + port; return false; }
    // An empty password would create a passwordless superuser even under
    // --auth scram-sha-256, so refuse instead of quietly building one.
    if (password.empty()) { err = L"密码不能为空"; return false; }
    // initdb --pwfile consumes the *first line* only: a password containing a
    // line break would be truncated on the server while we store the full
    // string, and every later psql connection would fail authentication.
    if (password.find_first_of(L"\r\n") != std::wstring::npos) {
        err = L"密码不能包含换行符";
        return false;
    }

    std::wstring missing;
    if (!compFilesUsable(c, compBinDirVer(c, ver), &missing)) {
        err = L"PostgreSQL " + ver + L" 安装不完整，缺少文件: " + missing +
              L"。请重新下载安装该版本后再初始化。";
        return false;
    }

    std::wstring dataDir = pgDataDir(c, ver);
    if (pgDataInitialized(ver)) { err = L"数据库已初始化"; return false; }
    if (!makeDirs(dataDir)) { err = L"无法创建数据目录"; return false; }

    std::wstring initdb;
    if (!findExe(Comp::Postgresql, ver, L"initdb.exe", initdb)) {
        err = L"未找到 initdb.exe"; return false;
    }

    // write temp pw file to system temp (outside data dir so initdb sees empty dir).
    // Random-ish name: a fixed name like lnpp_pwfile.tmp could collide with a
    // stale/foreign file of the same name and feed initdb the wrong password.
    std::wstring pwFile;
    if (!makeTempFile(L"lnp", pwFile)) {
        err = L"无法创建临时密码文件";
        return false;
    }
    if (!writeFileText(pwFile, password)) {
        err = L"无法写入临时密码文件: " + pwFile;
        DeleteFileW(pwFile.c_str());
        return false;
    }

    std::wstring args = L"-D \"" + dataDir + L"\" -U " + user +
                        L" -E UTF8 --locale=C -A scram-sha-256 --pwfile=\"" + pwFile + L"\"";

    RunResult r = runProcessCapture(initdb, args, compBinDirVer(c, ver), 120000);
    DeleteFileW(pwFile.c_str());
    if (!r.ok) {
        err = L"initdb 失败: " + r.output;
        return false;
    }

    // persist settings (password stored DPAPI-encrypted)
    iniSet(L"pg.user", user);
    pgStorePassword(password);
    iniSet(L"pg.port", effPort);

    if (!genPgConfig(ver, dataDir)) { err = L"生成配置失败"; return false; }
    return true;
}

bool pgChangePassword(Comp c, const std::wstring& user, const std::wstring& password, std::wstring& err) {
    if (user.empty()) { err = L"用户名为空"; return false; }
    std::wstring sql = L"ALTER USER " + pgEscapeIdent(user) +
                       L" WITH PASSWORD " + pgEscapeLiteral(password) + L";";
    RunResult r;
    if (!pgRunSql(c, iniGet(L"ver.postgresql", L""), L"", sql, r)) {
        err = r.output.empty() ? L"修改密码失败" : r.output;
        return false;
    }
    if (lowerStr(user) == lowerStr(pgUser())) pgStorePassword(password);
    return true;
}

bool pgCreateUser(Comp c, const std::wstring& user, const std::wstring& password, std::wstring& err) {
    if (user.empty()) { err = L"用户名为空"; return false; }
    std::wstring sql = L"CREATE USER " + pgEscapeIdent(user) +
                       L" WITH PASSWORD " + pgEscapeLiteral(password) + L";";
    RunResult r;
    if (!pgRunSql(c, iniGet(L"ver.postgresql", L""), L"", sql, r)) {
        err = r.output.empty() ? L"创建用户失败" : r.output;
        return false;
    }
    return true;
}

bool pgDropUser(Comp c, const std::wstring& user, std::wstring& err) {
    if (user.empty()) { err = L"用户名为空"; return false; }
    std::wstring sql = L"DROP USER IF EXISTS " + pgEscapeIdent(user) + L";";
    RunResult r;
    if (!pgRunSql(c, iniGet(L"ver.postgresql", L""), L"", sql, r)) {
        err = r.output.empty() ? L"删除用户失败" : r.output;
        return false;
    }
    return true;
}

bool pgListUsers(std::vector<std::wstring>& users, std::wstring& err) {
    users.clear();
    std::wstring ver = iniGet(L"ver.postgresql", L"");
    if (ver.empty()) { err = L"未选择 PostgreSQL 版本"; return false; }
    if (!pgRunningVer(Comp::Postgresql, ver)) { err = L"PostgreSQL 未运行"; return false; }
    RunResult r;
    if (!pgRunSql(Comp::Postgresql, ver, L"-t -A",
                  L"SELECT rolname FROM pg_roles WHERE rolname NOT LIKE 'pg\\_%' ORDER BY 1", r)) {
        err = r.output;
        return false;
    }
    std::wstringstream ss(r.output);
    std::wstring line;
    while (std::getline(ss, line)) {
        line = trimStr(line);
        if (!line.empty()) users.push_back(line);
    }
    return true;
}

bool pgBackup(Comp c, std::wstring& backupFile, std::wstring& err) {
    std::wstring ver = iniGet(L"ver.postgresql", L"");
    if (ver.empty()) { err = L"未选择 PostgreSQL 版本"; return false; }
    // must be running to dump
    if (!pgRunningVer(c, ver)) {
        err = L"PostgreSQL 未运行，无法备份";
        return false;
    }
    std::wstring pgDumpall;
    if (!findExe(Comp::Postgresql, ver, L"pg_dumpall.exe", pgDumpall)) {
        err = L"未找到 pg_dumpall.exe"; return false;
    }
    makeDirs(backupDir());
    if (backupFile.empty())
        backupFile = joinPath(backupDir(), L"postgresql-" + ver + L"-" + nowStamp() + L".sql");
    // port/user come from settings.ini and land on the command line
    std::wstring port = pgPort();
    std::wstring user = pgUser();
    if (!validPort(port)) { err = L"端口号无效: " + port; return false; }
    if (!pgValidIdent(user)) { err = L"用户名含非法字符: " + user; return false; }
    std::wstring cmd = L"-h 127.0.0.1 -p " + port + L" -U " + user +
                       L" -f \"" + backupFile + L"\"";
    RunResult r = runProcessCapture(pgDumpall, cmd, compBinDirVer(c, ver), 120000,
                                    {{L"PGPASSWORD", pgPassword()}});
    if (!r.ok) {
        err = L"pg_dumpall 失败: " + r.output;
        return false;
    }
    return true;
}

// ============================ mysql ============================

std::wstring myUser() { return iniGet(L"mysql.user", L"root"); }

// Same DPAPI scheme as pgStorePassword, separate keys. There is deliberately
// no "default" password: an unset value means the root password was never set
// here, which is exactly what --initialize-insecure leaves behind, and callers
// must be able to tell that apart from a password.
static void myStorePassword(const std::wstring& password) {
    std::wstring enc = dpProtect(password);
    if (!enc.empty()) {
        iniSet(L"mysql.password.enc", enc);
        iniDelete(L"mysql.password");
    } else {
        // DPAPI failure is rare but possible; keep working on the plaintext
        // key rather than losing the password entirely (same trade as PG).
        iniSet(L"mysql.password", password);
    }
}

std::wstring myPassword() {
    std::wstring enc = iniGet(L"mysql.password.enc", L"");
    if (!enc.empty()) {
        std::wstring p = dpUnprotect(enc);
        if (!p.empty()) return p;
    }
    return iniGet(L"mysql.password", L"");
}
std::wstring mysqlPort() { return iniGet(L"mysql.port", L"3306"); }

// A MySQL account name the GUI is willing to build SQL and command lines
// from: at most 32 chars (the server's own limit) and only identifier-safe
// characters. Quotes / semicolons / whitespace / NUL are rejected here so no
// caller can inject through the combo box.
static bool myValidUser(const std::wstring& s) {
    if (s.empty() || s.size() > 32) return false;
    for (wchar_t c : s) {
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                  (c >= L'0' && c <= L'9') || c == L'_' || c == L'$';
        if (!ok) return false;
    }
    return true;
}

static bool myValidHost(const std::wstring& s) {
    if (s.empty() || s.size() > 255) return false;
    for (wchar_t c : s) {
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                  (c >= L'0' && c <= L'9') || c == L'_' || c == L'-' ||
                  c == L'.' || c == L'%';
        if (!ok) return false;
    }
    return true;
}

// The user list is shown as "name@host" (that is how mysql.user spells an
// account), but SQL and the command line want the two halves apart.
bool mySplitAccount(const std::wstring& text, std::wstring& user,
                    std::wstring& host) {
    size_t at = text.rfind(L'@');
    if (at == std::wstring::npos) {
        user = text;
        host = L"localhost";
    } else {
        user = text.substr(0, at);
        host = text.substr(at + 1);
    }
    if (host.empty()) host = L"localhost";
    return myValidUser(user) && myValidHost(host);
}

// 'name'@'host' for CREATE/ALTER/DROP USER.
static std::wstring myIdent(const std::wstring& user, const std::wstring& host) {
    return L"'" + user + L"'@'" + host + L"'";
}

// MySQL string literal escaping. Single quotes double, backslashes double —
// the default sql_mode does NOT include NO_BACKSLASH_ESCAPES, so a bare
// backslash inside a literal is an escape character and would silently eat
// the next character of the password.
std::wstring myEscapeLiteral(const std::wstring& s) {
    std::wstring out = L"'";
    for (wchar_t c : s) {
        if (c == L'\'' || c == L'\\') out += c;
        out += c;
    }
    out += L'\'';
    return out;
}

std::wstring myAuthClause(const std::wstring& password) {
    return L"IDENTIFIED WITH mysql_native_password BY " + myEscapeLiteral(password);
}

// A newline in a password would truncate both the option-file line it lands
// in and any SQL file it is written to, so the server would end up with a
// different secret than the manager stored — the same failure mode pgInit
// guards against with its --pwfile rules.
static bool myValidPassword(const std::wstring& p, std::wstring& why) {
    if (p.empty()) { why = L"密码不能为空"; return false; }
    if (p.find_first_of(L"\r\n") != std::wstring::npos) { why = L"密码不能包含换行符"; return false; }
    return true;
}

// Write a temporary --defaults-extra-file holding the credentials. Every
// MySQL client tool reads [client], so one file serves mysql / mysqladmin /
// mysqldump. The point of the exercise: -p<password> on a command line is
// readable by every process-listing tool on the machine, and MYSQL_PWD is
// deprecated by the vendor. The caller owns the file and deletes it.
// pwdOverride (when non-null) replaces the stored password — used right after
// a --initialize-insecure, when root still has the empty password.
static bool myCredsFile(std::wstring& path, std::wstring& err,
                        const std::wstring* pwdOverride) {
    std::wstring user = myUser();
    if (!myValidUser(user)) {
        err = L"MySQL 用户名含非法字符（只允许字母、数字、下划线、$）: " + user;
        return false;
    }
    std::wstring pwd = pwdOverride ? *pwdOverride : myPassword();
    if (pwd.find_first_of(L"\r\n") != std::wstring::npos) {
        err = L"MySQL 密码含换行符，无法写入凭据文件（请重新设置密码）";
        return false;
    }
    if (!makeTempFile(L"lnm", path)) { err = L"无法创建临时凭据文件"; return false; }
    // writeFileText emits UTF-8 without a BOM, which is what MySQL option
    // files are specified to be.
    std::wstring content = L"[client]\r\nuser = " + user + L"\r\n";
    if (!pwd.empty()) content += L"password = " + pwd + L"\r\n";
    if (!writeFileText(path, content)) {
        err = L"无法写入临时凭据文件: " + path;
        DeleteFileW(path.c_str());
        return false;
    }
    return true;
}

// Quote one mysql client argument so paths containing spaces survive both the
// Windows command line and the client's own parser.
static std::wstring myQuoteClientArg(const std::wstring& value) {
    return L"\"" + replaceAll(value, L"\"", L"\\\"") + L"\"";
}

// Run one statement batch through mysql.exe. See myCredsFile for the password
// override. On failure returns false with out.output holding the reason.
static bool myRunSql(const std::wstring& sql, RunResult& out,
                     const std::wstring* pwdOverride = nullptr) {
    out = RunResult();
    std::wstring ver = iniGet(L"ver.mysql", L"");
    if (ver.empty()) { out.output = L"未选择 MySQL 版本"; return false; }
    std::wstring port = mysqlPort();
    if (!validPort(port)) { out.output = L"端口号无效: " + port; return false; }
    if (!myValidUser(myUser())) {
        out.output = L"MySQL 用户名含非法字符: " + myUser();
        return false;
    }
    std::wstring mysql;
    if (!findExe(Comp::Mysql, ver, L"mysql.exe", mysql)) {
        out.output = L"未找到 mysql.exe";
        return false;
    }
    std::wstring creds, cerr;
    if (!myCredsFile(creds, cerr, pwdOverride)) { out.output = cerr; return false; }
    // The statement travels through a temp file, not the command line: SQL here
    // routinely contains a password literal, and command lines are visible to
    // every process listing on the machine.
    std::wstring sqlFile;
    if (!makeTempFile(L"lnm", sqlFile)) {
        DeleteFileW(creds.c_str());
        out.output = L"无法创建临时 SQL 文件";
        return false;
    }
    if (!writeFileText(sqlFile, sql + L"\r\n")) {
        DeleteFileW(creds.c_str());
        DeleteFileW(sqlFile.c_str());
        out.output = L"无法写入临时 SQL 文件: " + sqlFile;
        return false;
    }
    std::wstring cmd = L"--defaults-extra-file=" + myQuoteClientArg(creds) +
                       L" -h 127.0.0.1 -P " + port +
                       L" --default-character-set=utf8mb4 --batch --skip-column-names" +
                       L" --execute \"source " + myQuoteClientArg(toForward(sqlFile)) + L"\"";
    RunResult r = runProcessCapture(mysql, cmd, compBinDirVer(Comp::Mysql, ver), 20000);
    DeleteFileW(creds.c_str());
    DeleteFileW(sqlFile.c_str());
    if (!r.ok) {
        out.output = r.output.empty() ? L"SQL 执行失败" : r.output;
        return false;
    }
    out = r;
    return true;
}

bool myDataInitialized(Comp c, const std::wstring& ver) {
    // --initialize writes the mysql system schema (and a db.opt per schema),
    // so its presence is the equivalent of PostgreSQL's PG_VERSION marker.
    return dirExists(joinPath(myDataDir(c, ver), L"mysql"));
}

// Initialize an empty data dir with --initialize-insecure. Split out of
// myInit because the restore path needs the same step without the password
// dance that follows it.
static bool myInitializeDataDir(Comp c, const std::wstring& ver, std::wstring& err) {
    if (myDataInitialized(c, ver)) { err = L"数据库已初始化"; return false; }
    std::wstring dataDir = myDataDir(c, ver);
    // mysqld initializes into an EMPTY directory only; a half-written dir from
    // a failed earlier run would otherwise be adopted silently.
    if (dirExists(dataDir)) {
        if (!listSubDirs(dataDir).empty() || !listFiles(dataDir, L"*").empty()) {
            err = L"数据目录非空，拒绝初始化: " + dataDir;
            return false;
        }
    }
    std::wstring mysqld;
    if (!findExe(Comp::Mysql, ver, L"mysqld.exe", mysqld)) {
        err = L"未找到 mysqld.exe";
        return false;
    }
    // my.ini carries datadir / port / log-error into this one-shot run; it is
    // the very file the later start uses.
    if (!genMyConfig(ver)) { err = L"生成 my.ini 失败"; return false; }
    std::wstring ini = joinPath(compDataVerDir(Comp::Mysql, ver), L"my.ini");
    std::wstring logFile = joinPath(logsDir(), L"mysql-" + ver + L".log");
    logMsg(L"mysql", L"初始化数据目录 " + dataDir + L"（日志: " + logFile + L"）");
    RunResult r = runProcessCapture(mysqld,
        L"--defaults-file=\"" + ini + L"\" --initialize-insecure",
        compBinDirVer(c, ver), 300000);
    // Judge by the exit code first, the directory second: a failed --initialize
    // can still leave a half-written mysql/ system schema behind (exactly what
    // happened with the 8.4 unknown-variable abort), and a bare "dir exists"
    // check would then bless a cluster whose next start dies with
    // "Table 'mysql.plugin' doesn't exist".
    if (!r.ok || !myDataInitialized(c, ver)) {
        err = L"初始化失败: " + (!r.output.empty()
              ? r.output
              : L"数据目录未生成或不可用，请查看日志 " + logFile);
        // The directory was verified empty (or absent) before init, so
        // everything in it came from this failed run — a half-written cluster
        // that would otherwise block every retry (and poison the next start
        // with "Table 'mysql.plugin' doesn't exist"). Park it in the Recycle
        // Bin rather than deleting it, consistent with the restore rollback.
        if (dirExists(dataDir)) {
            if (recycleTree(dataDir))
                logMsg(L"mysql", L"已把失败的数据目录移入回收站: " + dataDir);
            else
                logMsg(L"mysql", L"失败的数据目录无法移走，请手工删除后重试: " + dataDir);
        }
        return false;
    }
    return true;
}

bool myInit(Comp c, const std::wstring& ver, const std::wstring& password,
            const std::wstring& port, std::wstring& err) {
    std::wstring why;
    if (!myValidPassword(password, why)) { err = why; return false; }
    std::wstring effPort = port.empty() ? L"3306" : port;
    if (!validPort(effPort)) { err = L"端口号无效（应为 1-65535）: " + port; return false; }
    // Everything below reads ver.mysql (myRunSql, compStart's compStatus), so
    // pin it to the version being initialized instead of relying on whatever
    // the ini happens to say.
    iniSet(L"ver.mysql", ver);

    if (!myInitializeDataDir(c, ver, err)) return false;

    // --initialize-insecure leaves root@localhost with an EMPTY password. An
    // empty-password server on any port is a takeover waiting to happen, so
    // the password is set before returning: start once with the empty
    // password, ALTER USER, then verify the new one actually authenticates.
    iniSet(L"mysql.user", L"root");
    iniSet(L"mysql.port", effPort);
    // No myStorePassword yet: myRunSql must still connect with the empty
    // password this step exists to replace.
    std::wstring emptyPw;
    std::wstring serr;
    if (!compStart(c, serr)) {
        err = L"初始化后启动失败: " + serr;
        return false;
    }
    RunResult ar;
    if (!myRunSql(L"ALTER USER 'root'@'localhost' " +
                  myAuthClause(password) + L";", ar, &emptyPw)) {
        std::wstring stopErr;
        compStop(c, stopErr);
        err = L"设置 root 密码失败: " + ar.output;
        return false;
    }
    // Store only after the server accepted it, then prove the new secret
    // works before tearing the temporary instance down.
    myStorePassword(password);
    RunResult vr;
    if (!myRunSql(L"SELECT 1;", vr)) {
        std::wstring stopErr;
        compStop(c, stopErr);
        err = L"密码已设置但验证连接失败: " + vr.output;
        return false;
    }
    // Leave it stopped, like PostgreSQL after initdb: the 启动 button (and
    // 随管理器自动启动) is what brings it up.
    std::wstring stopErr;
    if (!compStop(c, stopErr)) {
        err = L"初始化已完成，但停止临时实例失败: " + stopErr;
        return false;
    }
    logMsg(L"mysql", L"MySQL " + ver + L" 初始化完成（root 密码已设置），点「启动」运行");
    return true;
}

bool myChangePassword(Comp c, const std::wstring& user, const std::wstring& password,
                     std::wstring& err) {
    (void)c;   // SQL targets the current ini selection; the component never varies.
    std::wstring u, h, why;
    if (!mySplitAccount(user, u, h)) {
        err = L"用户名含非法字符（只允许字母、数字、下划线、$）: " + user;
        return false;
    }
    if (!myValidPassword(password, why)) { err = why; return false; }
    RunResult r;
    if (!myRunSql(L"ALTER USER " + myIdent(u, h) + L" " +
                  myAuthClause(password) + L";", r)) {
        err = r.output.empty() ? L"修改密码失败" : r.output;
        return false;
    }
    // Keep the stored secret in sync only when the account the manager
    // actually connects as changed. Another host's root (for example
    // 'root'@'%') is a different account; adopting its password would break
    // every later client call made as 'root'@'localhost'.
    if (lowerStr(u) == L"root" && lowerStr(h) == L"localhost") myStorePassword(password);
    return true;
}

bool myCreateUser(Comp c, const std::wstring& user, const std::wstring& password,
                  std::wstring& err) {
    (void)c;   // SQL targets the current ini selection; the component never varies.
    std::wstring u, h, why;
    if (!mySplitAccount(user, u, h)) {
        err = L"用户名含非法字符（只允许字母、数字、下划线、$）: " + user;
        return false;
    }
    // New accounts stay local: the manager, template, and README all assume
    // loopback-only access. Existing remote accounts can still be changed or
    // dropped above; they are just never created here.
    if (lowerStr(h) != L"localhost") {
        err = L"新建账号只支持 localhost，请不要指定其他主机: " + user;
        return false;
    }
    if (!myValidPassword(password, why)) { err = why; return false; }
    RunResult r;
    if (!myRunSql(L"CREATE USER " + myIdent(u, h) + L" " +
                  myAuthClause(password) + L";", r)) {
        err = r.output.empty() ? L"创建用户失败" : r.output;
        return false;
    }
    return true;
}

bool myDropUser(Comp c, const std::wstring& user, std::wstring& err) {
    (void)c;   // SQL targets the current ini selection; the component never varies.
    std::wstring u, h;
    if (!mySplitAccount(user, u, h)) {
        err = L"用户名含非法字符（只允许字母、数字、下划线、$）: " + user;
        return false;
    }
    RunResult r;
    if (!myRunSql(L"DROP USER IF EXISTS " + myIdent(u, h) + L";", r)) {
        err = r.output.empty() ? L"删除用户失败" : r.output;
        return false;
    }
    return true;
}

bool myListUsers(std::vector<std::wstring>& users, std::wstring& err) {
    users.clear();
    std::wstring ver = iniGet(L"ver.mysql", L"");
    if (ver.empty()) { err = L"未选择 MySQL 版本"; return false; }
    if (!myRunningVer(ver)) { err = L"MySQL 未运行"; return false; }
    RunResult r;
    if (!myRunSql(L"SELECT user, host FROM mysql.user ORDER BY user, host;", r)) {
        err = r.output;
        return false;
    }
    // --batch --skip-column-names gives one "user<TAB>host" per row; system
    // accounts (mysql.sys / mysql.session, the anonymous '' users) are noise
    // in a GUI list, the same way pg_roles filters pg\_%.
    std::wstringstream ss(r.output);
    std::wstring line;
    while (std::getline(ss, line)) {
        line = trimStr(line);
        if (line.empty()) continue;
        size_t tab = line.find(L'\t');
        std::wstring u = tab == std::wstring::npos ? line : trimStr(line.substr(0, tab));
        std::wstring host = tab == std::wstring::npos ? L"" : trimStr(line.substr(tab + 1));
        if (u == L"mysql.sys" || u == L"mysql.session" || u == L"mysql.infoschema") continue;
        // The page works in name@host form, even though the client returns the
        // two columns tab-separated.
        users.push_back(u + L"@" + host);
    }
    return true;
}

bool myBackup(Comp c, std::wstring& backupFile, std::wstring& err) {
    std::wstring ver = iniGet(L"ver.mysql", L"");
    if (ver.empty()) { err = L"未选择 MySQL 版本"; return false; }
    // must be running to dump
    if (!myRunningVer(ver)) { err = L"MySQL 未运行，无法备份"; return false; }
    std::wstring port = mysqlPort();
    if (!validPort(port)) { err = L"端口号无效: " + port; return false; }
    if (!myValidUser(myUser())) { err = L"MySQL 用户名含非法字符: " + myUser(); return false; }
    std::wstring mysqldump;
    if (!findExe(Comp::Mysql, ver, L"mysqldump.exe", mysqldump)) {
        err = L"未找到 mysqldump.exe"; return false;
    }
    makeDirs(backupDir());
    if (backupFile.empty())
        backupFile = joinPath(backupDir(), L"mysql-" + ver + L"-" + nowStamp() + L".sql");
    std::wstring creds, cerr;
    if (!myCredsFile(creds, cerr)) { err = cerr; return false; }
    // --result-file instead of shell redirection: runProcessCapture has no
    // shell, and stdout capture would buffer a multi-GB dump in memory.
    // --set-gtid-purged=OFF: the default AUTO bakes this server's GTID set
    // into the file, which a different server rejects on restore.
    std::wstring cmd = L"--defaults-extra-file=" + myQuoteClientArg(creds) +
                       L" -h 127.0.0.1 -P " + port +
                       L" --default-character-set=utf8mb4 --all-databases --single-transaction --quick --routines --events" +
                       L" --triggers --add-drop-database --set-gtid-purged=OFF" +
                       L" --result-file=" + myQuoteClientArg(backupFile);
    RunResult r = runProcessCapture(mysqldump, cmd, compBinDirVer(c, ver), 600000);
    DeleteFileW(creds.c_str());
    if (!r.ok) {
        err = L"mysqldump 失败: " + r.output;
        return false;
    }
    return true;
}

bool myRestoreOutputOk(const std::wstring& output, std::wstring& firstRealError) {
    firstRealError.clear();
    std::vector<std::wstring> lines;
    std::wstringstream ss(output);
    std::wstring line;
    while (std::getline(ss, line)) lines.push_back(trimStr(line));

    // The mysql client prints failures as "ERROR <code> (<sqlstate>) at line
    // N: <message>". Judge the expected bootstrap collisions on the numeric
    // code, which survives a non-English lc_messages: 1007 is "database
    // exists", 1008 is "cannot drop a nonexistent database". Text matching is
    // only a fallback for output that somehow omits the code.
    // A duplicate TABLE is deliberately NOT tolerated: mysqldump emits
    // DROP TABLE IF EXISTS before every CREATE TABLE, so hitting "already
    // exists" there means the dump is being merged into a server that still
    // holds that data — the same rule pgRestoreOutputOk applies.
    for (const std::wstring& l : lines) {
        if (l.rfind(L"ERROR", 0) != 0) continue;
        int code = 0;
        size_t p = 5;
        while (p < l.size() && iswspace(l[p])) ++p;
        size_t q = p;
        while (q < l.size() && iswdigit(l[q])) ++q;
        if (q > p) code = _wtoi(l.substr(p, q - p).c_str());
        std::wstring low = lowerStr(l);
        bool tolerated = code == 1007 || code == 1008 ||
            low.find(L"database exists") != std::wstring::npos ||
            (low.find(L"already exists") != std::wstring::npos &&
             low.find(L"database") != std::wstring::npos);
        if (!tolerated && firstRealError.empty()) firstRealError = l;
    }
    return firstRealError.empty();
}

// Replay a dump through mysql.exe --force (continue past the expected
// collisions, then let myRestoreOutputOk judge the log). pwdOverride mirrors
// myRunSql: right after a rebuild, root has the empty password.
static bool myReplayDump(Comp c, const std::wstring& backupFile,
                         const std::wstring* pwdOverride, RunResult& out) {
    out = RunResult();
    std::wstring ver = iniGet(L"ver.mysql", L"");
    if (ver.empty()) { out.output = L"未选择 MySQL 版本"; return false; }
    std::wstring port = mysqlPort();
    if (!validPort(port)) { out.output = L"端口号无效: " + port; return false; }
    std::wstring mysql;
    if (!findExe(Comp::Mysql, ver, L"mysql.exe", mysql)) {
        out.output = L"未找到 mysql.exe";
        return false;
    }
    std::wstring creds, cerr;
    if (!myCredsFile(creds, cerr, pwdOverride)) { out.output = cerr; return false; }
    // "source" is the client's own file command, usable inside --execute:
    // runProcessCapture offers no stdin, so `mysql < file` is not an option.
    // Forward slashes in the path: the client parses the argument itself.
    std::wstring cmd = L"--defaults-extra-file=" + myQuoteClientArg(creds) +
                       L" -h 127.0.0.1 -P " + port +
                       L" --default-character-set=utf8mb4 --silent --force --execute \"source " +
                       myQuoteClientArg(toForward(backupFile)) + L"\"";
    RunResult r = runProcessCapture(mysql, cmd, compBinDirVer(c, ver), 600000);
    DeleteFileW(creds.c_str());
    out = r;
    return true;   // exit code judgement belongs to myRestoreOutputOk
}

// Put the pre-restore data dir back. The half-restored one is moved aside
// rather than deleted, so a failed attempt costs disk space, not data.
static void myRollbackRestore(const std::wstring& ver, const std::wstring& aside,
                              std::wstring& err) {
    if (aside.empty()) return;   // nothing was moved aside -> nothing to undo
    std::wstring dataDir = myDataDir(Comp::Mysql, ver);
    std::wstring e;
    if (myRunningVer(ver)) compStop(Comp::Mysql, e);
    if (dirExists(dataDir)) {
        std::wstring failed = dataDir + L".failed-" + nowStamp();
        MoveFileW(dataDir.c_str(), failed.c_str());
    }
    if (dirExists(aside) && MoveFileW(aside.c_str(), dataDir.c_str())) {
        compStart(Comp::Mysql, e);
        err += L"；已回滚到还原前的数据目录并重新启动";
    } else {
        err += L"；回滚失败，原数据目录仍在 " + aside;
    }
}

bool myRestoreBackup(Comp c, const std::wstring& backupFile, bool reinit,
                     std::wstring& err) {
    std::unique_lock<std::recursive_mutex> lk(g_compOpMtx[(int)c], std::try_to_lock);
    if (!lk.owns_lock()) { err = kCompBusyMsg; return false; }

    if (backupFile.empty() || !fileExists(backupFile)) { err = L"备份文件不存在"; return false; }
    std::wstring ver = iniGet(L"ver.mysql", L"");
    if (ver.empty()) { err = L"未选择 MySQL 版本"; return false; }
    if (!validPort(mysqlPort())) { err = L"端口号无效: " + mysqlPort(); return false; }
    if (!myValidUser(myUser())) { err = L"MySQL 用户名含非法字符: " + myUser(); return false; }

    std::wstring aside;                       // previous data dir, preserved
    std::wstring emptyPw;
    const std::wstring* replayPw = nullptr;   // password the server will have
    if (reinit) {
        // Stop first: MoveFileW on a datadir mysqld still holds fails.
        if (myRunningVer(ver) && !compStop(c, err)) {
            err = L"停止 MySQL 失败: " + err;
            return false;
        }
        std::wstring dataDir = myDataDir(c, ver);
        if (dirExists(dataDir)) {
            aside = dataDir + L".before-restore-" + nowStamp();
            if (!MoveFileW(dataDir.c_str(), aside.c_str())) {
                err = L"无法移走当前数据目录（可能仍被占用）: " + dataDir;
                return false;
            }
            logMsg(L"mysql", L"还原前已移走原数据目录: " + aside);
        }
        // Unlike PostgreSQL, no password dance here: an --all-databases dump
        // carries the mysql system schema, accounts included, so the root
        // password that comes out of the restore is the one the dump was
        // taken with. That may or may not match the stored one — the success
        // note below says so instead of pretending otherwise.
        if (!myInitializeDataDir(c, ver, err)) {
            myRollbackRestore(ver, aside, err);
            return false;
        }
        if (!compStart(c, err)) {
            myRollbackRestore(ver, aside, err);
            return false;
        }
        // The fresh server's root has no password yet — the dump sets it.
        replayPw = &emptyPw;
    } else if (!myRunningVer(ver)) {
        err = L"MySQL 未运行。请先启动，或勾选「还原前初始化」";
        return false;
    }

    RunResult r;
    myReplayDump(c, backupFile, replayPw, r);
    std::wstring firstReal;
    if (!r.ok || !myRestoreOutputOk(r.output, firstReal)) {
        err = L"恢复备份失败: " + (firstReal.empty() ? r.output : firstReal);
        if (reinit) myRollbackRestore(ver, aside, err);
        return false;
    }
    if (reinit) {
        // The data copies and the dump this restore consumed are now surplus;
        // anything dropped goes to the Recycle Bin, so a bad restore is still
        // undoable.
        pruneStaleDataCopies(Comp::Mysql);
        pruneOldBackups();
        err = L"已重建数据目录并还原。root 密码以备份时的为准；"
              L"之后连不上请用「初始化数据库」重来";
    }
    return true;
}

// ============================ nodejs / pm2 ============================

// Parse `pm2 jlist` output (array of objects) into PM2App records. Pure text
// parsing (no process / IO) — kept non-static so unit tests can cover it.
std::vector<PM2App> parsePm2List(const std::wstring& json) {
    std::vector<PM2App> apps;
    // jlist returns array of objects; split by top-level objects
    size_t pos = 0;
    while (pos < json.size()) {
        // find next '{'
        size_t open = json.find(L'{', pos);
        if (open == std::wstring::npos) break;
        // find matching '}' accounting for nested braces and strings
        int depth = 0;
        bool inStr = false;
        wchar_t strQuote = 0;
        size_t end = open;
        for (; end < json.size(); ++end) {
            wchar_t c = json[end];
            if (inStr) {
                if (c == L'\\') { ++end; continue; }
                if (c == strQuote) inStr = false;
                continue;
            }
            if (c == L'"') { inStr = true; strQuote = c; continue; }
            if (c == L'{') ++depth;
            else if (c == L'}') { --depth; if (depth == 0) break; }
        }
        if (end >= json.size()) break;
        std::wstring obj = json.substr(open, end - open + 1);

        PM2App app;
        // extract pm_id
        size_t k = obj.find(L"\"pm_id\"");
        if (k != std::wstring::npos) {
            size_t colon = obj.find(L':', k);
            size_t s = obj.find_first_of(L"0123456789", colon);
            size_t e2 = s;
            while (e2 < obj.size() && iswdigit(obj[e2])) e2++;
            app.id = (s != std::wstring::npos) ? _wtoi(obj.substr(s, e2 - s).c_str()) : -1;
        }
        // extract name
        k = obj.find(L"\"name\"");
        if (k != std::wstring::npos) {
            size_t colon = obj.find(L':', k);
            size_t q1 = obj.find(L'"', colon);
            size_t q2 = obj.find(L'"', q1 + 1);
            if (q1 != std::wstring::npos && q2 != std::wstring::npos)
                app.name = obj.substr(q1 + 1, q2 - q1 - 1);
        }
        // extract status
        k = obj.find(L"\"status\"");
        if (k != std::wstring::npos) {
            size_t colon = obj.find(L':', k);
            size_t q1 = obj.find(L'"', colon);
            size_t q2 = obj.find(L'"', q1 + 1);
            if (q1 != std::wstring::npos && q2 != std::wstring::npos)
                app.status = obj.substr(q1 + 1, q2 - q1 - 1);
        }
        // real OS pid of the forked app. pm2 reports "online" from its own
        // bookkeeping; when the child died without pm2 noticing (OOM kill, hard
        // crash) this pid is the only way to tell the row is stale.
        k = obj.find(L"\"pid\"");
        if (k != std::wstring::npos) {
            size_t colon = obj.find(L':', k);
            size_t s = obj.find_first_of(L"0123456789", colon);
            size_t e2 = s;
            while (e2 < obj.size() && iswdigit(obj[e2])) e2++;
            app.pid = (s != std::wstring::npos) ? _wtoi(obj.substr(s, e2 - s).c_str()) : 0;
        }
        // exec_interpreter (nested under pm2_env)
        k = obj.find(L"\"exec_interpreter\"");
        if (k != std::wstring::npos) {
            size_t colon = obj.find(L':', k);
            size_t q1 = obj.find(L'"', colon);
            size_t q2 = obj.find(L'"', q1 + 1);
            if (q1 != std::wstring::npos && q2 != std::wstring::npos)
                app.interpreter = obj.substr(q1 + 1, q2 - q1 - 1);
        }
        // restarts (the first find is the only one needed: same search)
        k = obj.find(L"\"restart_time\"");        if (k != std::wstring::npos) {
            size_t colon = obj.find(L':', k);
            size_t s = obj.find_first_of(L"0123456789", colon);
            size_t e2 = s;
            while (e2 < obj.size() && iswdigit(obj[e2])) e2++;
            app.restarts = (s != std::wstring::npos) ? _wtoi(obj.substr(s, e2 - s).c_str()) : 0;
        }
        if (app.id >= 0 && !app.name.empty())
            apps.push_back(app);
        pos = end + 1;
    }
    return apps;
}

std::vector<PM2App> nodePm2List() {
    // don't let pm2 jlist re-spawn a stopped daemon
    if (!nodeDaemonRunning()) return {};
    RunResult r = runPm2({L"jlist"});
    if (!r.ok) return {};
    std::vector<PM2App> apps = parsePm2List(r.output);
    // pm2 keeps reporting "online" for a child that died without it noticing
    // (OOM kill, hard crash). The UI used to show those rows as running with
    // 0 memory, which is exactly how a dead app looks healthy. Mark any row
    // whose pid is not a live node process so the list says what is really there.
    for (auto& a : apps) {
        if (a.status != L"online") continue;
        a.stale = !(a.pid != 0 && isPidAlive(a.pid) && processImageNameIs(a.pid, L"node.exe"));
    }
    return apps;
}

bool nodePm2Restart(int id, std::wstring& err) {
    RunResult r = runPm2({L"restart", std::to_wstring(id)});
    if (!r.ok) err = r.output.empty() ? L"pm2 restart 失败" : r.output;
    return r.ok;
}

bool nodePm2RestartAll(std::wstring& err) {
    RunResult r = runPm2({L"restart", L"all"});
    if (!r.ok) err = r.output.empty() ? L"pm2 restart all 失败" : r.output;
    return r.ok;
}

bool nodePm2Delete(int id, std::wstring& err) {
    RunResult r = runPm2({L"delete", std::to_wstring(id)});
    if (!r.ok) err = r.output.empty() ? L"pm2 delete 失败" : r.output;
    return r.ok;
}

bool nodePm2Stop(int id, std::wstring& err) {
    RunResult r = runPm2({L"stop", std::to_wstring(id)});
    if (!r.ok) err = r.output.empty() ? L"pm2 stop 失败" : r.output;
    return r.ok;
}

bool nodePm2Resurrect(std::wstring& err) {
    RunResult r = runPm2({L"resurrect"});
    // resurrect returns non-zero if no dump; that's ok
    if (!r.ok && r.output.find(L"File not found") == std::wstring::npos &&
        r.output.find(L"error") == std::wstring::npos) {
        err = r.output.empty() ? L"pm2 resurrect 失败" : r.output;
        return false;
    }
    // ensure every restored app runs on the bundled node (a bare "node"
    // interpreter resolves via pm2's own lookup, which ignores PATH and can
    // point at a removed system install -> apps start but never listen).
    // resurrect spawns the daemon, so wait for it to publish pm2.pid first:
    // listing too early returned an empty app list and silently skipped every
    // interpreter fix-up.
    std::wstring ver = iniGet(L"ver.nodejs", L"");
    std::wstring node = joinPath(compBinDirVer(Comp::Nodejs, ver), L"node.exe");
    if (!node.empty() && fileExists(node)) {
        if (!waitForPm2Daemon(5000)) {
            logMsg(L"pm2", L"resurrect 后守护进程未就绪，跳过 interpreter 修正");
            return true;   // apps may still come up; do not fail the whole op
        }
        std::wstring ln = lowerStr(node);
        for (auto& app : nodePm2List()) {
            if (!app.interpreter.empty() && lowerStr(app.interpreter) != ln) {
                runPm2({L"restart", std::to_wstring(app.id), L"--interpreter", node}, 20000);
            }
        }
    }
    return true;
}

// ============================ php (FastCGI) ============================
//
// Windows ships no PHP-FPM. The only FastCGI-capable binary in the official
// build is php-cgi.exe, which is run as
//
//     php-cgi.exe -c <ini> -b 127.0.0.1:<port>
//
// and answers requests one at a time (no worker pool, no fork). That single
// fact shapes everything below:
//
//   * one php-cgi per version, so pinning different projects to different PHP
//     versions works — but each version gets exactly one process, so a slow
//     script blocks every other request to that version;
//   * liveness is "is this port bound", not "is this pid alive", which keeps
//     the background status poller free of process spawns (see the note on
//     compRunningQuick) and survives php-cgi being restarted by hand.

namespace {

// True when some process has a LISTENING socket on 127.0.0.1:<port>.
//
// This reads the kernel's TCP table rather than probing with bind(). A bind
// probe has no way to tell "someone is listening" from "this port still has a
// connection in TIME_WAIT", and distinguishing them matters here: the probe
// cannot use SO_REUSEADDR (with it, every bind on a live port succeeds and the
// liveness check becomes useless), so without it a php-cgi that just served a
// request and was killed would still look alive — the pool would show 运行中
// for a dead process and the next 启动 would be refused as "already running".
bool tcpPortListening(const std::wstring& port) {
    if (!validPort(port)) return false;
    ULONG size = 0;
    DWORD rc = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                                   TCP_TABLE_OWNER_PID_ALL, 0);
    if (rc != ERROR_INSUFFICIENT_BUFFER || size < sizeof(DWORD)) return false;
    std::vector<BYTE> buf(size);
    rc = GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET,
                             TCP_TABLE_OWNER_PID_ALL, 0);
    if (rc != NO_ERROR) return false;
    auto* tbl = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
    // 127.0.0.1 held in a DWORD, little-endian: 7F 00 00 01 -> 0x0100007F.
    // 0.0.0.0 -> 0 counts too: a wildcard listener would stop php-cgi from
    // binding the same port, so treating it as "free" would hand the user a
    // php-cgi that dies on bind.
    const DWORD kLoopback = 0x0100007Fu;
    const DWORD kAnyAddr  = 0x00000000u;
    const USHORT want = htons((u_short)_wtoi(port.c_str()));
    for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID& r = tbl->table[i];
        if (r.dwState != MIB_TCP_STATE_LISTEN) continue;
        if (r.dwLocalAddr != kLoopback && r.dwLocalAddr != kAnyAddr) continue;
        if (r.dwLocalPort == want) return true;
    }
    return false;
}

std::wstring phpIniPath(const std::wstring& ver) {
    return joinPath(compDataVerDir(Comp::Php, ver), L"php.ini");
}

// Port ranges already claimed by some version other than `self`. Read from every
// php.verport.* key in settings.ini, NOT from the installed set: the guarantee
// that matters is "two running php-cgi never share a port", and a version whose
// directory is mid-move (or missing) would otherwise be invisible here and let
// a new version be handed its port. Keeping the key after a version is deleted
// is deliberate too — reinstalling that exact version restores the same port, so
// site configs already pointing at it keep working.
//
// Each entry is the version's FIRST port; the version owns workers() ports
// counting up from it, so a range — not a single number — is what has to stay
// disjoint. Two ranges that merely start differently can still collide.
std::vector<std::pair<int, int>> phpClaimedRanges(const std::wstring& self) {
    std::vector<std::pair<int, int>> out;
    // iniKeysWithPrefix returns the SUFFIX (the part after "php.verport."), so
    // the self-exclusion has to compare against the bare version. Comparing
    // against the prefixed key was always false, leaving the guard inert.
    std::wstring selfLow = lowerStr(self);
    for (const std::wstring& v : iniKeysWithPrefix(L"php.verport.")) {
        if (v == selfLow) continue;
        std::wstring p = iniGet(L"php.verport." + v, L"");
        if (!validPort(p)) continue;
        int first = _wtoi(p.c_str());
        out.push_back({first, first + phpWorkerCount(v) - 1});
    }
    return out;
}

}  // namespace

std::wstring phpBasePort() {
    std::wstring p = iniGet(L"php.baseport", L"9000");
    return validPort(p) ? p : std::wstring(L"9000");
}

// How many php-cgi processes a version runs. Windows has no FPM, so a single
// php-cgi handles requests strictly one at a time; more processes is the only
// way to get any concurrency. Clamped: 0 would make the version unstartable and
// anything past 32 is a typo, not a configuration.
int phpWorkerCount(const std::wstring& ver) {
    int n = _wtoi(iniGet(L"php.workers." + ver, L"1").c_str());
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    return n;
}

std::wstring phpPortFor(const std::wstring& ver) {
    std::wstring p = iniGet(L"php.verport." + ver, L"");
    return validPort(p) ? p : std::wstring();
}

// Every port this version owns, first to last. With one worker that is a single
// port; with several it is the consecutive range nginx round-robins over.
std::vector<std::wstring> phpPortsFor(const std::wstring& ver) {
    std::vector<std::wstring> out;
    std::wstring first = phpPortFor(ver);
    if (first.empty()) return out;
    int base = _wtoi(first.c_str());
    for (int i = 0; i < phpWorkerCount(ver); ++i) out.push_back(std::to_wstring(base + i));
    return out;
}

// nginx upstream name for a version running more than one php-cgi. The version
// is whatever directory name the user chose, so it is sanitised rather than
// trusted — nginx would reject some characters outright.
std::wstring phpUpstreamName(const std::wstring& ver) {
    std::wstring s;
    for (wchar_t c : ver)
        s.push_back((iswalnum(c) || c == L'_') ? c : L'_');
    return L"lnpp_php_" + s;
}

// Sanitising is lossy: "8.1" and "8_1" (or "8.1-rc1" and "8.1_rc1") collapse to
// the same upstream name, and two blocks with one name is a fatal "duplicate
// upstream". Disambiguate collisions by appending the index of the version in
// the sorted list, so names stay stable across runs.
static std::map<std::wstring, std::wstring> phpUpstreamNames() {
    std::vector<std::wstring> vers = compVersions(Comp::Php);
    std::map<std::wstring, std::wstring> out;
    std::map<std::wstring, int> seen;
    for (const std::wstring& v : vers) {
        std::wstring base = phpUpstreamName(v);
        int n = seen[base]++;
        out[v] = (n == 0) ? base : base + L"_" + std::to_wstring(n);
    }
    return out;
}

std::wstring phpEnsurePort(const std::wstring& ver, std::wstring& err) {
    std::wstring cur = phpPortFor(ver);
    if (!cur.empty()) {
        // Already assigned. Trust the assignment even when the port is busy —
        // if it is busy it is either our own php-cgi (we are being asked to
        // start it twice) or a leftover from a crash, and either way re-rolling
        // the number would break every site already pointing at it.
        return cur;
    }
    int workers = phpWorkerCount(ver);
    std::vector<std::pair<int, int>> claimed = phpClaimedRanges(ver);
    int base = _wtoi(phpBasePort().c_str());
    // Never hand out a port past the TCP maximum: phpWorkerCount can be 32, so
    // a baseport near 65535 would overflow the range and persist an address
    // php-cgi cannot bind.
    const int kMaxPort = 65535;
    int limit = kMaxPort - workers + 1;
    if (limit <= base) {
        err = L"php.baseport 太靠后，放不下 " + std::to_wstring(workers) + L" 个连续端口";
        return std::wstring();
    }
    for (int p = base; p < limit; ++p) {
        int last = p + workers - 1;
        // The whole range has to clear the other versions' ranges, not just the
        // first port: a 4-worker version starting at 9000 while another already
        // owns 9002 would collide on 9002-9003. On a clash, resume just past the
        // overlapping range instead of a whole stride — a stride stepped over
        // free candidates (a busy 9000 with workers=2 jumped to 9002 and missed
        // the free 9001).
        //
        // NB: `jumpTo` starts at p (not p+1). Starting it at p+1 made an
        // all-free candidate look like a clash and spun the loop to the end of
        // the range, so nothing was ever assignable.
        int jumpTo = p;
        for (const auto& r : claimed) {
            if (p <= r.second && last >= r.first) { jumpTo = r.second + 1; break; }
        }
        if (jumpTo > p) { p = jumpTo - 1; continue; }
        // Something else on the machine holds one of them (a system FastCGI,
        // another stack): skip past it. Same reasoning — step over only what is
        // actually taken.
        for (int q = p; q <= last; ++q) {
            if (tcpPortListening(std::to_wstring(q))) { jumpTo = q + 1; break; }
        }
        if (jumpTo > p) { p = jumpTo - 1; continue; }
        iniSet(L"php.verport." + ver, std::to_wstring(p));
        return std::to_wstring(p);
    }
    err = L"从 " + phpBasePort() + L" 起没有连续的 " + std::to_wstring(workers) + L" 个空闲端口可分配";
    return std::wstring();
}

// A version counts as running only when every one of its workers answers.
// Reporting "up" on a partial pool would let nginx send requests to a port
// nothing is listening on (502) while the UI shows green.
bool phpRunning(const std::wstring& ver) {
    std::vector<std::wstring> ports = phpPortsFor(ver);
    if (ports.empty()) return false;
    for (const std::wstring& p : ports)
        if (!tcpPortListening(p)) return false;
    return true;
}

static bool phpAnyRunning() {
    for (const std::wstring& v : compVersions(Comp::Php)) {
        if (phpRunning(v)) return true;
    }
    return false;
}

std::vector<PhpInstance> phpListPool() {
    std::vector<PhpInstance> out;
    std::wstring def = iniGet(L"ver.php", L"");
    for (const std::wstring& v : compVersions(Comp::Php)) {
        PhpInstance inst;
        inst.version = v;
        std::vector<std::wstring> ports = phpPortsFor(v);
        inst.workers = phpWorkerCount(v);
        inst.port = ports.empty() ? std::wstring() : ports.front();
        inst.running = phpRunning(v);
        inst.isDefault = (v == def);
        out.push_back(inst);
    }
    return out;
}

// Used when etc\php\php.ini.append is missing or empty. Same values as the
// shipped template: a version must still start on a broken install rather than
// being locked out, the same way genRedisConfig / genPgConfig fall back to their
// DEFAULT_* constants.
static const wchar_t* DEFAULT_PHP_APPEND =
    L"\r\n; ==== LNPP 追加片段（内置默认；etc\\php\\php.ini.append 缺失）====\r\n"
    L"extension_dir = \"{{EXTENSION_DIR}}\"\r\n"
    L"memory_limit = {{MEMORY_LIMIT}}\r\n"
    L"max_execution_time = {{MAX_EXECUTION_TIME}}\r\n"
    L"post_max_size = {{POST_MAX_SIZE}}\r\n"
    L"upload_max_filesize = {{UPLOAD_MAX_SIZE}}\r\n"
    L"date.timezone = {{DATE_TIMEZONE}}\r\n"
    L"display_errors = On\r\n"
    L"opcache.enable = 1\r\n"
    L"opcache.memory_consumption = 128\r\n";

bool genPhpConfig(const std::wstring& ver, std::wstring& err) {
    std::wstring dir = compDataVerDir(Comp::Php, ver);
    if (!makeDirs(dir)) { err = L"无法创建 PHP 配置目录: " + dir; return false; }
    std::wstring ini = phpIniPath(ver);
    // Generated once, then owned by the user: the "配置" button opens exactly
    // this file and they enable extensions in it, so regenerating on every
    // start would silently drop their edits. Delete it to get the defaults back.
    if (fileExists(ini)) return true;

    std::wstring binDir = compBinDirVer(Comp::Php, ver);
    // Say which file is missing and whether it is missing or just empty:
    // readFileText returns "" for both, and "模板缺失" for a zero-byte file sent
    // people looking for a file that is actually sitting right there.
    std::wstring prod = joinPath(binDir, L"php.ini-production");
    std::wstring dev  = joinPath(binDir, L"php.ini");
    std::wstring base = readFileText(prod);
    if (base.empty()) {
        base = readFileText(dev);
        if (base.empty()) {
            err = (dirExists(binDir) ? L"未找到或内容为空: " : L"目录不存在: ") +
                  binDir + L"\\php.ini-production（也试过 php.ini），PHP 组件可能解压不完整";
            return false;
        }
    }
    std::wstring tplPath = joinPath(compEtcDir(Comp::Php), L"php.ini.append");
    std::wstring tpl = readFileText(tplPath);
    if (tpl.empty()) {
        logMsg(L"php", L"模板缺失或为空: " + tplPath + L"，改用内置默认追加段");
        tpl = DEFAULT_PHP_APPEND;
    }
    std::map<std::wstring, std::wstring> kv;
    // Absolute: a relative extension_dir resolves against the process working
    // directory, which is not the PHP directory.
    kv[L"EXTENSION_DIR"]      = toForward(joinPath(binDir, L"ext"));
    kv[L"MEMORY_LIMIT"]       = L"256M";
    kv[L"MAX_EXECUTION_TIME"] = L"120";
    kv[L"POST_MAX_SIZE"]      = L"32M";
    kv[L"UPLOAD_MAX_SIZE"]    = L"32M";
    kv[L"DATE_TIMEZONE"]      = L"Asia/Shanghai";
    if (!writeFileText(ini, base + L"\r\n" + renderTemplate(tpl, kv))) {
        err = L"写入 php.ini 失败: " + ini;
        return false;
    }
    logMsg(L"php", L"已生成 " + ini);
    return true;
}

bool phpStart(const std::wstring& ver, std::wstring& err) {
    if (!compVersionUsable(Comp::Php, ver)) { err = L"PHP 版本不可用: " + ver; return false; }
    if (phpRunning(ver)) {
        // "Running" only means the ports are bound. If something else holds them
        // (a leftover php-cgi, another stack) we are not actually the backend,
        // and reporting success here would light the status dot over a process
        // the manager does not own.
        if (!ourPhpCgiPids(ver).empty()) return true;
        err = L"端口 " + phpPortFor(ver) + L" 已被非本管理器的进程占用（php-cgi 未运行）";
        return false;
    }
    if (!genPhpConfig(ver, err)) return false;

    if (phpEnsurePort(ver, err).empty()) return false;
    std::vector<std::wstring> ports = phpPortsFor(ver);

    std::wstring exe = joinPath(compBinDirVer(Comp::Php, ver), L"php-cgi.exe");
    if (!fileExists(exe)) { err = L"未找到 php-cgi.exe"; return false; }

    std::wstring ini = phpIniPath(ver);
    // One php-cgi per port. Windows has no FPM, so this list IS the concurrency
    // setting: N processes serve N requests at a time and nginx round-robins.
    std::vector<ProcInfo> spawned;
    for (const std::wstring& port : ports) {
        ProcInfo pi;
        std::wstring args = L"-c \"" + toForward(ini) + L"\" -b 127.0.0.1:" + port;
        if (!startProcessDetached(exe, args, compBinDirVer(Comp::Php, ver), pi)) {
            // Tear down the workers already running: leaving them behind would
            // hold ports for a pool the manager believes is down, and the next
            // start would fail to bind them again.
            std::wstring stopErr;
            phpStop(ver, stopErr);
            for (ProcInfo& p : spawned) CloseHandle(p.hProcess);
            err = L"启动 php-cgi 失败（端口 " + port + L"）";
            return false;
        }
        spawned.push_back(pi);
    }
    // php-cgi binds its port before it serves anything, so a short poll on the
    // ports is a real readiness check (and needs no process inspection).
    bool up = false;
    for (int i = 0; i < 50 && !up; ++i) {
        if (phpRunning(ver)) up = true;
        else Sleep(100);
    }
    for (ProcInfo& p : spawned) CloseHandle(p.hProcess);
    if (!up) {
        // A partial pool is worse than none: nginx would keep round-robining
        // into the ports that never came up. Take the whole version down again
        // so the state on screen matches reality.
        phpStop(ver, err);
        err = L"php-cgi 启动后未全部监听端口 " + ports.front() + L"-" + ports.back() +
              L"（检查 " + ini + L" 是否有效，例如 extension_dir 指错会直接退出）";
        return false;
    }
    logMsg(L"php", L"PHP " + ver + L" 已启动，" + std::to_wstring(ports.size()) +
                  L" 个 php-cgi，FastCGI 端口 " + ports.front() +
                  (ports.size() > 1 ? L"-" + ports.back() : L""));
    return true;
}

// Enumerate php-cgi.exe processes whose image lives under bin\php\<ver>.
// Matching on the process name alone would let us kill a php-cgi the user
// started outside the manager — the same mistake nginx made with its masters.
static std::vector<DWORD> ourPhpCgiPids(const std::wstring& ver) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    std::wstring ours = compBinDirVer(Comp::Php, ver);
    PROCESSENTRY32W pe = {0};
    pe.dwSize = sizeof(pe);
    // Win32 paths can reach 32767 chars (registry-style \\?\ prefixed), and the
    // PHP install tree can legitimately be deep. A fixed MAX_PATH buffer made
    // QueryFullProcessImageNameW fail with ERROR_INSUFFICIENT_BUFFER, and the
    // process was then silently skipped — so Stop killed nothing and blamed the
    // port on a foreign process. Grow the buffer until the name fits.
    std::vector<wchar_t> path(1024);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"php-cgi.exe") != 0) continue;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!h) continue;
            DWORD size = (DWORD)path.size();
            BOOL ok = QueryFullProcessImageNameW(h, 0, path.data(), &size);
            if (!ok) {
                while (path.size() < 32768 &&
                       GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
                    path.resize(path.size() * 2);
                    size = (DWORD)path.size();
                    ok = QueryFullProcessImageNameW(h, 0, path.data(), &size);
                }
            }
            CloseHandle(h);
            if (!ok) continue;
            // dirIsUnder, not a bare "is it a subdirectory" test: the Windows
            // php zip is flat, so php-cgi.exe sits DIRECTLY in bin\php\<ver>\.
            // Requiring e.size() > ours.size() here matched nothing at all, so
            // Stop killed nothing and then reported the still-bound port as
            // belonging to some foreign process.
            if (dirIsUnder(dirOf(std::wstring(path.data(), size)), ours))
                pids.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

bool phpStop(const std::wstring& ver, std::wstring& err) {
    std::vector<std::wstring> ports = phpPortsFor(ver);
    // php-cgi has no shutdown command; terminating it is the only option, and
    // it is safe because a php-cgi keeps nothing across requests (each request
    // is a fresh execution context). Killing by image path takes every worker
    // of this version, which is what we want.
    std::vector<DWORD> targets = ourPhpCgiPids(ver);
    std::vector<DWORD> killFailed;
    for (DWORD pid : targets) {
        if (!killProcessByPid(pid)) killFailed.push_back(pid);
    }
    if (ports.empty()) return true;   // never started, nothing to wait for
    for (int i = 0; i < 30; ++i) {
        bool allFree = true;
        for (const std::wstring& p : ports)
            if (tcpPortListening(p)) { allFree = false; break; }
        if (allFree) return true;
        Sleep(100);
    }
    // A port still bound after killing every php-cgi we own. Say which of the two
    // things happened: our own processes refused to die (permission, or the pid
    // was recycled mid-wait) is a different problem from a stranger holding the
    // port, and the old message claimed the latter unconditionally — which sent
    // the user looking for a process that does not exist.
    std::vector<std::wstring> stuck;
    for (const std::wstring& p : ports)
        if (tcpPortListening(p)) stuck.push_back(p);
    if (!killFailed.empty()) {
        std::wstring ids;
        for (size_t i = 0; i < killFailed.size(); ++i) {
            if (i) ids += L",";
            ids += std::to_wstring(killFailed[i]);
        }
        err = L"无法结束本管理器的 php-cgi（PID " + ids + L"，可能权限不足或进程已退出）";
        return false;
    }
    if (!stuck.empty()) {
        std::wstring list;
        for (size_t i = 0; i < stuck.size(); ++i) {
            if (i) list += L",";
            list += stuck[i];
        }
        err = L"端口 " + list + L" 仍被占用：本管理器的 php-cgi 已结束，"
              L"该端口由其它程序监听（请确认没有另一套 php-cgi 在跑）";
        return false;
    }
    return true;
}

// The upstream blocks for {{PHP_UPSTREAM}} in nginx.conf.tpl, or "" when every
// version runs a single php-cgi (the common case — it needs no upstream at all,
// so a stock nginx.conf.tpl works).
//
// A version that runs N>1 processes needs one, because fastcgi_pass to a bare
// address pins the site to a single serial process; the upstream is what makes
// nginx spread requests over the pool.
std::wstring phpUpstreamBlock() {
    std::wstring out;
    std::map<std::wstring, std::wstring> names = phpUpstreamNames();
    for (const std::wstring& v : compVersions(Comp::Php)) {
        std::vector<std::wstring> ports = phpPortsFor(v);
        if (ports.size() < 2) continue;
        if (!out.empty()) out += L"\r\n";
        out += L"    upstream " + names[v] + L" {\r\n";
        for (const std::wstring& p : ports)
            out += L"        server 127.0.0.1:" + p + L";\r\n";
        out += L"    }\r\n";
    }
    return out;
}

// What a php site's fastcgi_pass should name: the upstream when the version
// runs a pool, otherwise the single address. Kept in one place so a site is
// written the same way every time it is added.
std::wstring phpFastcgiTarget(const std::wstring& ver) {
    std::vector<std::wstring> ports = phpPortsFor(ver);
    if (ports.empty()) return std::wstring();
    if (ports.size() == 1) return L"127.0.0.1:" + ports.front();
    auto names = phpUpstreamNames();
    auto it = names.find(ver);
    // An uninstalled version is absent from the map; fall back to the
    // unsuffixed name rather than emitting an empty fastcgi_pass target.
    return it != names.end() ? it->second : phpUpstreamName(ver);
}

// Rewrite the fastcgi_pass target of every site that points at `ver`, so a
// change in worker count follows through to sites that already exist.
//
// This is not optional housekeeping: phpUpstreamBlock only declares an upstream
// for versions with >1 worker, so when a pool collapses back to one process the
// old sites keep naming an upstream that is no longer generated and nginx -t
// fails with "unknown upstream" — from then on every start, reload and version
// switch fails too. The other direction silently bypasses the pool.
//
// Sites are matched on whichever form they were written in (bare address or
// upstream name) rather than on the current target, so a site left over from
// before the last change is still found. Only the fastcgi_pass argument is
// touched; every other byte of the user's file is preserved.
int phpRewriteSitesFor(const std::wstring& ver, std::wstring& err) {
    std::wstring want = phpFastcgiTarget(ver);
    if (want.empty()) {
        err = L"PHP " + ver + L" 没有可用端口，无法重写站点";
        return -1;
    }
    // Both the name this version could have been referenced by before the change
    // and the one it will be referenced by after. The old name may have been
    // suffixed (a collision loser), so match both forms.
    std::vector<std::wstring> from = {L"127.0.0.1:" + phpPortFor(ver), phpUpstreamName(ver)};
    {
        auto names = phpUpstreamNames();
        for (const auto& kv : names)
            if (kv.first == ver) from.push_back(kv.second);
    }
    std::wstring dir = nginxVhostSourceDir();
    int changed = 0;
    for (const std::wstring& f : listFiles(dir, L"conf")) {
        if (f.rfind(L"_template", 0) == 0) continue;
        std::wstring path = joinPath(dir, f);
        std::wstring content = readFileText(path);
        if (content.empty()) continue;
        bool touches = false;
        for (const std::wstring& needle : from)
            if (!needle.empty() && content.find(needle) != std::wstring::npos) { touches = true; break; }
        if (!touches) continue;

        // Replace only the argument of a fastcgi_pass directive. A whole-word
        // match keeps a site that merely mentions the same digits in a comment
        // or a server_name from being edited, and skipping commented-out lines
        // keeps the user's disabled copies intact.
        std::wstring out;
        out.reserve(content.size() + 64);
        size_t pos = 0;
        bool fileChanged = false;
        while (pos <= content.size()) {
            size_t nl = content.find(L'\n', pos);
            bool last = (nl == std::wstring::npos);
            std::wstring line = content.substr(pos, last ? std::wstring::npos : nl - pos);
            std::wstring trimmed = trimStr(line);
            size_t fp = trimmed.find(L"fastcgi_pass");
            bool isDirective = fp != std::wstring::npos &&
                               (fp == 0 || iswspace(trimmed[fp - 1])) &&
                               trimmed.compare(0, fp, std::wstring()) == 0;
            // `fastcgi_pass` must start the (uncommented) line: anything after a
            // '#' is a comment as far as nginx is concerned.
            size_t hash = trimmed.find(L'#');
            if (hash != std::wstring::npos && fp != std::wstring::npos && fp > hash)
                isDirective = false;
            if (isDirective) {
                std::wstring rhs = trimStr(trimmed.substr(fp + wcslen(L"fastcgi_pass")));
                if (rhs != want) {
                    // Preserve the leading indentation and any trailing ';' /
                    // comment, swapping only the target token.
                    size_t indent = line.find_first_not_of(L" \t");
                    std::wstring pad = (indent == std::wstring::npos) ? L"" : line.substr(0, indent);
                    std::wstring tail;
                    size_t semi = rhs.find(L';');
                    if (semi != std::wstring::npos) tail = rhs.substr(semi);
                    else {
                        size_t hash2 = rhs.find(L'#');
                        if (hash2 != std::wstring::npos) tail = rhs.substr(hash2);
                    }
                    line = pad + L"fastcgi_pass " + want + tail;
                    ++changed;
                    fileChanged = true;
                }
            }
            out += line;
            if (last) break;
            out += L"\n";
            pos = nl + 1;
        }
        if (fileChanged && !writeFileText(path, out)) {
            err = L"重写站点 " + f + L" 的 fastcgi_pass 失败";
            return -1;
        }
    }
    return changed;
}

// ============================ php extensions ============================
//
// php.ini is a line-oriented file the user owns: they enable extensions, tweak
// limits, add their own settings. So extension management here only ever
// rewrites the `extension=` / `;extension=` lines and copies every other line
// through unchanged — regenerating the file from a model would drop whatever
// they typed next to it.

// One canonical spelling for an extension: "curl", "php_curl" and
// "php_curl.dll" all mean the same thing to php, and users write all three, so
// every comparison must go through here or a checkbox written as "CURL" silently
// fails to match the parsed "curl" and turns the extension off.
std::wstring normalizeExtensionName(const std::wstring& raw) {
    std::wstring s = lowerStr(trimStr(raw));
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"')
        s = s.substr(1, s.size() - 2);
    if (s.rfind(L"php_", 0) == 0) s = s.substr(4);
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".dll") == 0)
        s = s.substr(0, s.size() - 4);
    if (s.empty() ||
        s.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789_") != std::wstring::npos)
        return std::wstring();
    return s;
}

// "  extension = curl" -> name "curl". Rejects extension_dir, comments, junk.
static bool parseExtensionLine(const std::wstring& line, std::wstring& name) {
    std::wstring s = trimStr(line);
    if (s.empty() || s[0] == L';' || s[0] == L'#') return false;
    if (s.compare(0, 9, L"extension") != 0) return false;
    size_t i = 9;
    if (i < s.size() && (s[i] == L'_' || s[i] == L'-')) return false;   // extension_dir
    while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) ++i;
    if (i >= s.size() || s[i] != L'=') return false;
    ++i;
    while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) ++i;
    std::wstring val = trimStr(s.substr(i));
    if (val.empty()) return false;
    // Drop a trailing comment ("extension=curl ; needed by ...") and quotes.
    size_t sc = val.find(L';');
    if (sc != std::wstring::npos) val = trimStr(val.substr(0, sc));
    if (val.size() >= 2 && val.front() == L'"' && val.back() == L'"')
        val = val.substr(1, val.size() - 2);
    name = normalizeExtensionName(val);
    return !name.empty();
}

// Same, but also recognises the commented-out form, so the caller can tell
// "switched off" apart from "never mentioned".
static bool parseExtensionLineAny(const std::wstring& line, std::wstring& name, bool& enabled) {
    std::wstring s = trimStr(line);
    if (s.empty() || s[0] == L'#') return false;
    bool commented = false;
    if (s[0] == L';') { commented = true; s = trimStr(s.substr(1)); }
    if (!parseExtensionLine(s, name)) return false;
    enabled = !commented;
    return true;
}

std::map<std::wstring, bool> phpParseExtensionLines(const std::wstring& iniText) {
    std::map<std::wstring, bool> out;
    size_t pos = 0;
    while (pos <= iniText.size()) {
        size_t nl = iniText.find(L'\n', pos);
        bool last = (nl == std::wstring::npos);
        std::wstring line = iniText.substr(pos, last ? std::wstring::npos : nl - pos);
        std::wstring name;
        bool enabled = false;
        if (parseExtensionLineAny(line, name, enabled)) out[name] = enabled;
        if (last) break;
        pos = nl + 1;
    }
    return out;
}

std::vector<PhpExtension> phpListExtensions(const std::wstring& ver, std::wstring& err) {
    if (!compVersionUsable(Comp::Php, ver)) { err = L"PHP 版本不可用: " + ver; return {}; }
    std::wstring perr;
    if (!genPhpConfig(ver, perr)) { err = perr; return {}; }
    std::map<std::wstring, bool> state = phpParseExtensionLines(readFileText(phpIniPath(ver)));

    std::map<std::wstring, PhpExtension> byName;
    for (const std::wstring& f : listFiles(joinPath(compBinDirVer(Comp::Php, ver), L"ext"), L"dll")) {
        std::wstring base = f;
        if (base.size() > 4) base = base.substr(0, base.size() - 4);
        std::wstring lower = lowerStr(base);
        if (lower.rfind(L"php_", 0) == 0) lower = lower.substr(4);
        if (lower.empty()) continue;
        PhpExtension e;
        e.name = lower;
        e.dll = f;
        e.loaded = true;
        byName[lower] = e;
    }
    // An entry php.ini asks for but the build does not ship is the case worth
    // surfacing: it fails at startup with a warning nobody ever sees, because
    // php-cgi writes it to stderr and we start it detached.
    for (const auto& kv : state) {
        if (byName.find(kv.first) != byName.end()) continue;
        PhpExtension e;
        e.name = kv.first;
        e.dll = L"php_" + kv.first + L".dll";
        e.loaded = false;
        byName[kv.first] = e;
    }
    for (auto& kv : byName) kv.second.enabled = state.count(kv.first) ? state[kv.first] : false;

    std::vector<PhpExtension> out;
    out.reserve(byName.size());
    for (auto& kv : byName) out.push_back(kv.second);
    // Enabled first, then entries whose dll is missing (they need attention),
    // then the rest by name — stable and scannable.
    std::sort(out.begin(), out.end(), [](const PhpExtension& a, const PhpExtension& b) {
        if (a.enabled != b.enabled) return a.enabled > b.enabled;
        if (a.loaded != b.loaded) return a.loaded < b.loaded;
        return naturalGt(a.name, b.name);
    });
    return out;
}

std::wstring phpRewriteExtensionLines(const std::wstring& iniText,
                                      const std::vector<std::wstring>& wanted,
                                      int* changedOut) {
    // Normalise the requested set the same way parsing does, so a caller passing
    // "CURL" or "php_curl.dll" (both legal php spellings) does not silently
    // switch the extension off.
    std::set<std::wstring> want;
    for (const std::wstring& w : wanted) {
        std::wstring n = normalizeExtensionName(w);
        if (!n.empty()) want.insert(n);
    }
    int changed = 0;
    std::wstring out;
    out.reserve(iniText.size() + 256);
    size_t pos = 0;
    while (pos <= iniText.size()) {
        size_t nl = iniText.find(L'\n', pos);
        bool last = (nl == std::wstring::npos);
        std::wstring line = iniText.substr(pos, last ? std::wstring::npos : nl - pos);
        // Keep the line's own line-ending: rebuilding every line as bare "\n"
        // turned a CRLF file into mixed endings, and made every rewritten line
        // look "changed" even when the content was identical.
        std::wstring eol;
        if (!line.empty() && line.back() == L'\r') { eol = L"\r"; line.pop_back(); }
        std::wstring name;
        bool enabled = false;
        if (parseExtensionLineAny(line, name, enabled)) {
            // Minimal edit: insert or remove the leading ';' and touch nothing
            // else. Rebuilding the line as "extension=<name>" would silently
            // rewrite the user's spacing ("extension = curl" -> "extension=curl"),
            // which both shows up as a change it did not need to make and
            // contradicts the promise that only the enable state moves.
            bool shouldBeOn = want.count(name) > 0;
            size_t first = line.find_first_not_of(L" \t");
            std::wstring repl = line;
            if (first != std::wstring::npos) {
                bool isCommented = (line[first] == L';');
                if (shouldBeOn && isCommented) {
                    repl = line.substr(0, first) + line.substr(first + 1);
                } else if (!shouldBeOn && !isCommented) {
                    repl = line.substr(0, first) + L";" + line.substr(first);
                }
            }
            if (repl != line) ++changed;
            out += repl;
        } else {
            out += line;
        }
        out += eol;
        if (last) break;
        out += L"\n";
        pos = nl + 1;
    }
    if (changedOut) *changedOut = changed;
    return out;
}

int phpApplyExtensions(const std::wstring& ver, const std::vector<std::wstring>& wanted,
                      std::wstring& err) {
    if (!compVersionUsable(Comp::Php, ver)) { err = L"PHP 版本不可用: " + ver; return -1; }
    std::wstring perr;
    if (!genPhpConfig(ver, perr)) { err = perr; return -1; }
    std::wstring ini = phpIniPath(ver);
    std::wstring text = readFileText(ini);
    if (text.empty()) { err = L"读取 php.ini 失败: " + ini; return -1; }

    int changed = 0;
    std::wstring out = phpRewriteExtensionLines(text, wanted, &changed);
    if (changed == 0) return 0;
    if (!writeFileText(ini, out)) { err = L"写入 php.ini 失败: " + ini; return -1; }
    logMsg(L"php", L"PHP " + ver + L" 的扩展设置已更新（" + std::to_wstring(changed) +
                  L" 行），需要重启该版本生效");
    return changed;
}

// Scan a site's live config for a fastcgi_pass pointing at one of `targets`.
// Only real directives count: a commented-out copy and a token that merely
// starts with the needle ("127.0.0.1:900" inside "127.0.0.1:9000") must not
// make the site look dependent. Bare-substring matching did both, so port 900
// reported every site on 9000.
static bool siteTargetsFastcgi(const std::wstring& content,
                               const std::vector<std::wstring>& targets) {
    size_t pos = 0;
    while (pos <= content.size()) {
        size_t nl = content.find(L'\n', pos);
        bool last = (nl == std::wstring::npos);
        std::wstring line = trimStr(content.substr(pos, last ? std::wstring::npos : nl - pos));
        if (!line.empty() && line[0] != L'#' && line[0] != L';') {
            size_t fp = line.find(L"fastcgi_pass");
            bool isDir = fp != std::wstring::npos &&
                          (fp == 0 || iswspace(line[fp - 1])) &&
                          line.compare(0, fp, std::wstring()) == 0;
            if (isDir) {
                std::wstring rhs = trimStr(line.substr(fp + wcslen(L"fastcgi_pass")));
                size_t hash = rhs.find(L'#');
                if (hash != std::wstring::npos) rhs = trimStr(rhs.substr(0, hash));
                // The token must end here: a following ';' or whitespace ends it,
                // so "900" cannot match inside "9000".
                for (const std::wstring& t : targets) {
                    if (rhs.size() < t.size()) continue;
                    if (rhs.compare(0, t.size(), t) != 0) continue;
                    if (rhs.size() == t.size()) return true;
                    wchar_t after = rhs[t.size()];
                    if (iswspace(after) || after == L';') return true;
                }
            }
        }
        if (last) break;
        pos = nl + 1;
    }
    return false;
}

std::vector<std::wstring> phpSitesUsingPort(const std::wstring& port) {
    std::vector<std::wstring> out;
    if (!validPort(port)) return out;
    // A site targets a php version either by address (single worker) or by
    // upstream name (a pool), and which one is in force depends on a setting
    // that can change after the site was written. So match both: any port in
    // the addressed version's range, and any upstream name derived from a
    // version whose range contains this port.
    std::vector<std::wstring> needles = {L"127.0.0.1:" + port};
    {
        std::map<std::wstring, std::wstring> names = phpUpstreamNames();
        for (const std::wstring& v : compVersions(Comp::Php)) {
            std::vector<std::wstring> ps = phpPortsFor(v);
            if (std::find(ps.begin(), ps.end(), port) == ps.end()) continue;
            auto it = names.find(v);
            needles.push_back(it != names.end() ? it->second : phpUpstreamName(v));
            needles.push_back(phpUpstreamName(v));
        }
    }
    std::wstring dedup;
    std::wstring dir = nginxVhostSourceDir();
    for (const std::wstring& f : listFiles(dir, L"conf")) {
        if (f.rfind(L"_template", 0) == 0) continue;
        std::wstring content = readFileText(joinPath(dir, f));
        if (!siteTargetsFastcgi(content, needles)) continue;
        std::wstring name = f.substr(0, f.size() - 5);
        // One site can reference a version twice (the two .php location blocks);
        // list it once. std::wstring::find works here — no need for a std::string
        // detour, which previously lost the string at the first non-ASCII byte.
        if (dedup.find(L"\n" + name + L"\n") != std::wstring::npos) continue;
        dedup += L"\n" + name + L"\n";
        out.push_back(name);
    }
    return out;
}

std::wstring phpSitesUsingPortText(const std::wstring& port) {
    std::vector<std::wstring> sites = phpSitesUsingPort(port);
    if (sites.empty()) return std::wstring();
    std::wstring names;
    for (size_t i = 0; i < sites.size(); ++i) {
        if (i) names += L"、";
        names += sites[i];
    }
    return L"站点 " + names + L" 将无法访问";
}
