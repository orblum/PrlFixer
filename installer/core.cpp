#include "core.h"
#include <shlobj.h>
#include <sddl.h>
#include <aclapi.h>
#include <string.h>

namespace inst {

static const wchar_t kReal[] = L"prl_umdd10x64.dll";    // Parallels D3D10/11 driver, loaded by our layer
static const wchar_t kReal9[] = L"prl_umddx64.dll";     // Parallels D3D9 driver, loaded by our layer
static const wchar_t kValue[] = L"UserModeDriverNameX64";
static const wchar_t kDesc[] = L"Parallels Display Adapter";
static const char kFixText[] = "# all fixes on; one line \"-<name>\" turns a fix off (f16clamp cbfix cbwin twinprobe bufwrap)\r\n";

// ---------------------------------------------------------------- system hooks
static bool DeleteAtReboot(const std::wstring& p) { return MoveFileExW(p.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT) != 0; }

// Removes "delete <p> at the next restart" from the pending file operations, so a file
// placed again before the restart (reinstall, rollback) is not deleted then.
static void CancelDeleteAtReboot(const std::wstring& p) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager", 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &k)) return;
    DWORD type = 0, size = 0;
    if (!RegQueryValueExW(k, L"PendingFileRenameOperations", nullptr, &type, nullptr, &size) && type == REG_MULTI_SZ && size) {
        std::vector<wchar_t> buf(size / sizeof(wchar_t) + 2, 0);
        if (!RegQueryValueExW(k, L"PendingFileRenameOperations", nullptr, nullptr, (BYTE*)buf.data(), &size)) {
            // Pairs of strings (source, target); an empty target means delete. Targets are
            // empty strings, so walk the whole buffer instead of stopping at an empty one.
            std::vector<std::wstring> s;
            const size_t n = size / sizeof(wchar_t);
            for (size_t i = 0; i < n;) { std::wstring x(&buf[i]); i += x.size() + 1; s.push_back(x); }
            while (!s.empty() && s.back().empty() && s.size() % 2) s.pop_back();   // final terminator
            std::vector<wchar_t> out;
            bool removed = false;
            const std::wstring me = L"\\??\\" + p;
            for (size_t i = 0; i + 1 < s.size(); i += 2) {
                if (s[i].empty()) continue;
                if (s[i + 1].empty() && !_wcsicmp(s[i].c_str(), me.c_str())) { removed = true; continue; }
                for (int j = 0; j < 2; ++j) { out.insert(out.end(), s[i + j].begin(), s[i + j].end()); out.push_back(0); }
            }
            out.push_back(0);
            if (removed) {
                if (out.size() <= 1) RegDeleteValueW(k, L"PendingFileRenameOperations");
                else RegSetValueExW(k, L"PendingFileRenameOperations", 0, REG_MULTI_SZ, (const BYTE*)out.data(), (DWORD)(out.size() * sizeof(wchar_t)));
            }
        }
    }
    RegCloseKey(k);
}

Target Default() {
    Target t;
    t.root = HKEY_LOCAL_MACHINE;
    t.classKey = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    t.systemDir = sys;
    PWSTR pd = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd))) {
        t.configDir = std::wstring(pd) + L"\\PrlFixer";
        t.stateDir = t.configDir + L"\\rollback";
    }
    CoTaskMemFree(pd);
    t.deleteAtReboot = DeleteAtReboot;
    t.cancelDeleteAtReboot = CancelDeleteAtReboot;
    return t;
}

// ---------------------------------------------------------------- helpers
static std::wstring Join(const std::vector<std::wstring>& v) {
    std::wstring s;
    for (size_t i = 0; i < v.size(); ++i) s += (i ? L"|" : L"") + v[i];
    return s;
}
static std::vector<std::wstring> Split(const std::wstring& s) {
    std::vector<std::wstring> v;
    for (size_t a = 0;;) {
        size_t b = s.find(L'|', a);
        v.push_back(s.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a));
        if (b == std::wstring::npos) return v;
        a = b + 1;
    }
}
static bool Same(const std::wstring& a, const std::wstring& b) { return !_wcsicmp(a.c_str(), b.c_str()); }
static bool Has(const std::vector<std::wstring>& v, const std::wstring& name) {
    for (auto& e : v) if (Same(e, name)) return true;
    return false;
}
static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static std::wstring Err(DWORD e) { return L" (error " + std::to_wstring(e) + L")"; }

static bool ReadFileAll(const std::wstring& p, std::vector<unsigned char>& out) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER n = {};
    bool ok = GetFileSizeEx(h, &n) && n.QuadPart < (1 << 30);
    std::vector<unsigned char> data;
    if (ok) {
        data.resize((size_t)n.QuadPart);
        DWORD got = 0;
        ok = data.empty() || (ReadFile(h, data.data(), (DWORD)data.size(), &got, nullptr) && got == data.size());
    }
    CloseHandle(h);
    if (ok) out.swap(data);
    return ok;
}
// Writes p.new, then moves it over p: p is always either the old or the complete new file.
static bool WriteNew(const std::wstring& p, const void* data, size_t size) {
    std::wstring tmp = p + L".new";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, data, (DWORD)size, &put, nullptr) && put == size && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}
static bool Commit(const std::wstring& p) {
    return MoveFileExW((p + L".new").c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
static bool WriteAtomic(const std::wstring& p, const void* data, size_t size) { return WriteNew(p, data, size) && Commit(p); }

// A DLL that a running program has loaded cannot be overwritten or deleted,
// but it can be renamed: move it aside, then delete it now or at the next reboot.
static bool MoveAside(const Target& t, const std::wstring& p, const Log& log) {
    std::wstring old;
    for (unsigned n = 0;; ++n) {   // an earlier .old file may still be in use: pick a free name
        old = p + L".old-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(n);
        if (MoveFileExW(p.c_str(), old.c_str(), 0)) break;
        const DWORD e = GetLastError();
        if ((e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) || n == 99) { log(L"cannot move " + p + Err(e)); return false; }
    }
    if (!DeleteFileW(old.c_str())) {
        if (t.deleteAtReboot) t.deleteAtReboot(old);
        log(L"  the previous file is in use by a running program; deleted at the next restart: " + old);
    }
    return true;
}
static bool PlaceFile(const Target& t, const std::wstring& p, const std::vector<unsigned char>& data, const Log& log) {
    if (t.cancelDeleteAtReboot) t.cancelDeleteAtReboot(p);   // an earlier install or rollback may have scheduled it
    if (!WriteNew(p, data.data(), data.size())) { log(L"cannot write " + p + L".new"); return false; }
    if (Exists(p) && !MoveAside(t, p, log)) { DeleteFileW((p + L".new").c_str()); return false; }
    if (!Commit(p)) { log(L"cannot place " + p + Err(GetLastError())); return false; }
    return true;
}

static bool ReadMulti(HKEY k, std::vector<std::wstring>& out) {
    DWORD type = 0, size = 0;
    if (RegQueryValueExW(k, kValue, nullptr, &type, nullptr, &size) || type != REG_MULTI_SZ) return false;
    std::vector<wchar_t> buf(size / sizeof(wchar_t) + 2, 0);
    if (RegQueryValueExW(k, kValue, nullptr, nullptr, (BYTE*)buf.data(), &size)) return false;
    out.clear();
    for (const wchar_t* s = buf.data(); *s; s += wcslen(s) + 1) out.push_back(s);
    return true;
}
static bool WriteMulti(const Target& t, const std::wstring& sub, const std::vector<std::wstring>& v) {
    std::vector<wchar_t> buf;
    for (auto& s : v) { buf.insert(buf.end(), s.begin(), s.end()); buf.push_back(0); }
    buf.push_back(0);
    HKEY k;
    if (RegOpenKeyExW(t.root, (t.classKey + L"\\" + sub).c_str(), 0, KEY_SET_VALUE, &k)) return false;
    LSTATUS r = RegSetValueExW(k, kValue, 0, REG_MULTI_SZ, (const BYTE*)buf.data(), (DWORD)(buf.size() * sizeof(wchar_t)));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

// The value lists the D3D9, D3D10 and D3D11 drivers; every entry is set to our layer.
struct Adapter { std::wstring sub; std::vector<std::wstring> value; };

static std::vector<Adapter> FindAdapters(const Target& t) {
    std::vector<Adapter> list;
    HKEY cls;
    if (RegOpenKeyExW(t.root, t.classKey.c_str(), 0, KEY_READ, &cls)) return list;
    wchar_t name[256];
    for (DWORD i = 0;; ++i) {
        DWORD n = 256;
        if (RegEnumKeyExW(cls, i, name, &n, nullptr, nullptr, nullptr, nullptr)) break;
        HKEY k;
        if (RegOpenKeyExW(cls, name, 0, KEY_READ, &k)) continue;
        wchar_t desc[256] = {};
        DWORD ds = sizeof(desc) - sizeof(wchar_t), type = 0;
        Adapter a;
        if (!RegQueryValueExW(k, L"DriverDesc", nullptr, &type, (BYTE*)desc, &ds) && type == REG_SZ &&
            !_wcsnicmp(desc, kDesc, wcslen(kDesc)) && ReadMulti(k, a.value)) {
            a.sub = name;
            list.push_back(a);
        }
        RegCloseKey(k);
    }
    RegCloseKey(cls);
    return list;
}

// fix.txt: administrators and SYSTEM full control, users read only (a user who
// could write it could turn the fixes off for everyone).
static bool SecureConfig(const std::wstring& p) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;BU)", SDDL_REVISION_1, &sd, nullptr)) return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    bool ok = GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) &&
              SetNamedSecurityInfoW(const_cast<wchar_t*>(p.c_str()), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                    nullptr, nullptr, dacl, nullptr) == ERROR_SUCCESS;
    LocalFree(sd);
    return ok;
}
static bool MakeDir(const std::wstring& d, const Log& log) {
    int r = SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
    if (r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS) return true;
    log(L"cannot create " + d + Err(r));
    return false;
}

// ---------------------------------------------------------------- in use until restart
// The kernel reads the registration when the display adapter starts, so the D3D9/10/11
// drivers registered now stay loaded until Windows restarts, and when one of them is
// ours, so are our other files (the layer loads the decoder).
static std::vector<std::wstring> InUse(const std::vector<Adapter>& registered, const std::vector<std::wstring>& ours) {
    std::vector<std::wstring> v;
    for (auto& a : registered)
        for (size_t i = 0; i < a.value.size(); ++i) v.push_back(a.value[i]);
    for (auto& name : ours)
        if (Has(v, name)) { v.insert(v.end(), ours.begin(), ours.end()); break; }
    return v;
}
// Deletes one of our files; one still in use stays until the next restart.
static bool RemoveFile(const Target& t, const std::vector<std::wstring>& inUse, const std::wstring& name, const Log& log) {
    const std::wstring p = t.systemDir + L"\\" + name;
    if (!Exists(p)) return true;
    if (Has(inUse, name)) {
        if (t.deleteAtReboot && t.deleteAtReboot(p)) log(L"kept " + p + L" until the next restart (in use until then), deleted then");
        else log(L"kept " + p + L" (in use until the next restart); delete it after restarting" + Err(GetLastError()));
        return true;
    }
    if (!MoveAside(t, p, log)) return false;
    log(L"removed " + p);
    return true;
}
static void LogWhenActive(bool registrationChanged, const Log& log) {
    if (registrationChanged) log(L"restart Windows to apply: the display driver reads the registration at startup");
    else log(L"programs started from now on use it (restart the game)");
}

// ---------------------------------------------------------------- state
// state.txt (UTF-16), one record per line:
//   file <name> present|absent     <name>.bak holds the previous copy if present
//   config created|existed         whether the first install created fix.txt
//   key <subkey> <a|b|c>           previous UserModeDriverNameX64 of an adapter
static std::wstring StateFile(const Target& t) { return t.stateDir + L"\\state.txt"; }
static std::wstring Backup(const Target& t, const std::wstring& name) { return t.stateDir + L"\\" + name + L".bak"; }
static std::wstring ConfigFile(const Target& t) { return t.configDir + L"\\fix.txt"; }

struct FileRec { std::wstring name; bool present; };
struct KeyRec { std::wstring sub; std::vector<std::wstring> value; };
struct State { std::vector<FileRec> files; std::vector<KeyRec> keys; bool configCreated = false; };

static bool LoadState(const Target& t, State& st) {
    std::vector<unsigned char> raw;
    if (!ReadFileAll(StateFile(t), raw)) return false;
    const std::wstring s((const wchar_t*)raw.data(), raw.size() / sizeof(wchar_t));
    for (size_t a = 0; a < s.size();) {
        size_t b = s.find(L'\n', a);
        if (b == std::wstring::npos) b = s.size();
        const std::wstring line = s.substr(a, b - a);
        a = b + 1;
        if (line == L"config created") { st.configCreated = true; continue; }
        const size_t sp1 = line.find(L' '), sp2 = sp1 == std::wstring::npos ? sp1 : line.find(L' ', sp1 + 1);
        if (sp2 == std::wstring::npos) continue;
        const std::wstring kind = line.substr(0, sp1), name = line.substr(sp1 + 1, sp2 - sp1 - 1), rest = line.substr(sp2 + 1);
        if (kind == L"file") st.files.push_back({ name, rest == L"present" });
        else if (kind == L"key") st.keys.push_back({ name, Split(rest) });
    }
    return true;
}

// Records the state to return to on rollback. When an earlier install's state exists, its
// records are kept (installing again, or upgrading, must not make the installed version
// the state to return to); only an adapter that no longer registers our layer (Parallels
// Tools rewrote it) gets its current value recorded. *kept: an earlier state was reused.
static bool SaveState(const Target& t, const std::vector<Payload>& dlls, const std::vector<Adapter>& ads, const Log& log, bool* kept) {
    if (!MakeDir(t.stateDir, log)) return false;
    State old;
    const bool have = LoadState(t, old);
    std::vector<std::wstring> ours;
    for (auto& d : dlls) ours.push_back(d.name);
    std::wstring s;
    for (auto& d : dlls) {
        const FileRec* rec = nullptr;
        for (auto& f : old.files) if (Same(f.name, d.name)) rec = &f;
        if (rec) { s += L"file " + d.name + (rec->present ? L" present\n" : L" absent\n"); continue; }
        const std::wstring p = t.systemDir + L"\\" + d.name;
        if (Exists(p)) {
            std::vector<unsigned char> data;
            if (!ReadFileAll(p, data) || !WriteAtomic(Backup(t, d.name), data.data(), data.size())) { log(L"cannot back up " + p); return false; }
            s += L"file " + d.name + L" present\n";
        } else {
            s += L"file " + d.name + L" absent\n";
        }
    }
    if (have) s += old.configCreated ? L"config created\n" : L"config existed\n";
    else s += Exists(ConfigFile(t)) ? L"config existed\n" : L"config created\n";
    for (auto& a : ads) {
        const KeyRec* rec = nullptr;
        for (auto& k : old.keys) if (k.sub == a.sub) rec = &k;
        bool registersOurs = false;
        for (size_t i = 0; i < a.value.size(); ++i) if (Has(ours, a.value[i])) registersOurs = true;
        s += L"key " + a.sub + L" " + Join(rec && registersOurs ? rec->value : a.value) + L"\n";
    }
    if (!WriteAtomic(StateFile(t), s.data(), s.size() * sizeof(wchar_t))) { log(L"cannot write " + StateFile(t)); return false; }
    *kept = have;
    return true;
}
// ---------------------------------------------------------------- commands
bool Install(const Target& t, const std::vector<Payload>& dlls, const Log& log, bool* restart) {
    if (dlls.empty()) { log(L"nothing to install"); return false; }
    for (auto& d : dlls)
        if (d.data.size() < 2 || d.data[0] != 'M' || d.data[1] != 'Z') {
            log(d.name + L" is missing or damaged: nothing changed");
            return false;
        }
    const std::wstring layer = dlls.front().name;

    const std::vector<Adapter> ads = FindAdapters(t);
    if (ads.empty()) { log(L"no Parallels display adapter found: nothing changed"); return false; }
    for (const wchar_t* real : { kReal, kReal9 })
        if (!Exists(t.systemDir + L"\\" + real)) { log(std::wstring(real) + L" not found in " + t.systemDir + L" (Parallels Tools missing?): nothing changed"); return false; }
    for (auto& a : ads)
        if (a.value.size() < 2) { log(L"adapter " + a.sub + L": no D3D10/11 driver registered (" + Join(a.value) + L"): nothing changed"); return false; }

    bool kept = false;
    if (!SaveState(t, dlls, ads, log, &kept)) { log(L"nothing changed"); return false; }
    log(kept ? L"kept the state from before the first install in " + t.stateDir : L"saved the current state to " + t.stateDir);

    for (auto& d : dlls) {
        const std::wstring p = t.systemDir + L"\\" + d.name;
        if (!PlaceFile(t, p, d.data, log)) { log(L"run rollback to restore the saved state"); return false; }
        log(L"installed " + p);
    }

    bool ok = true, registrationChanged = false;
    for (auto& a : ads) {
        log(L"adapter " + a.sub + L": " + Join(a.value));
        std::vector<std::wstring> v = a.value, replaced;
        for (size_t i = 0; i < v.size(); ++i) {
            if (Same(v[i], layer)) continue;
            if (!Same(v[i], kReal) && !Same(v[i], kReal9) && !Has(replaced, v[i])) {   // another program's layer, or an earlier version of this one
                replaced.push_back(v[i]);
                log(L"  replaces " + v[i] + L": no longer used (its file is left as is; rollback registers it again)");
            }
            v[i] = layer;
        }
        if (v == a.value) log(L"  already registered");
        else if (WriteMulti(t, a.sub, v)) { log(L"  now:  " + Join(v)); registrationChanged = true; }
        else { log(L"  cannot write the registry value"); ok = false; }
    }

    if (!MakeDir(t.configDir, log)) ok = false;
    else {
        const std::wstring cfg = ConfigFile(t);
        if (!Exists(cfg) && !WriteAtomic(cfg, kFixText, sizeof(kFixText) - 1)) { log(L"cannot write " + cfg); ok = false; }
        else if (!SecureConfig(cfg)) { log(L"cannot set the permissions of " + cfg); ok = false; }
        else log(L"switch file " + cfg + L" (administrators only)");
    }
    if (restart) *restart = registrationChanged;
    if (!ok) { log(L"run rollback to restore the saved state"); return false; }
    LogWhenActive(registrationChanged, log);
    return true;
}

bool Rollback(const Target& t, const Log& log, bool* restart) {
    State st;
    if (!LoadState(t, st)) { log(L"no saved state: nothing to roll back"); return true; }
    const std::vector<FileRec>& files = st.files;
    const std::vector<KeyRec>& keys = st.keys;
    const bool configCreated = st.configCreated;
    std::vector<std::wstring> ours;
    for (auto& f : files) ours.push_back(f.name);
    const std::vector<Adapter> before = FindAdapters(t);
    const std::vector<std::wstring> inUse = InUse(before, ours);

    bool ok = true, registrationChanged = false;
    for (auto& f : files) {
        const std::wstring p = t.systemDir + L"\\" + f.name;
        if (f.present) {
            std::vector<unsigned char> old;
            if (ReadFileAll(Backup(t, f.name), old) && PlaceFile(t, p, old, log)) log(L"restored the previous " + p);
            else { log(L"cannot restore the previous " + p); ok = false; }
        } else if (!RemoveFile(t, inUse, f.name, log)) {
            ok = false;
        }
    }
    if (configCreated && Exists(ConfigFile(t))) {
        if (DeleteFileW(ConfigFile(t).c_str())) log(L"removed " + ConfigFile(t));
        else { log(L"cannot remove " + ConfigFile(t) + Err(GetLastError())); ok = false; }
    }
    // Registry: only entries that still name one of our files go back to what they were;
    // an entry another program registered after the install is kept.
    for (auto& k : keys) {
        const Adapter* cur = nullptr;
        for (auto& a : before) if (a.sub == k.sub) cur = &a;
        if (!cur) { log(L"adapter " + k.sub + L": not found any more, skipped"); continue; }
        std::vector<std::wstring> v = cur->value;
        for (size_t i = 0; i < v.size(); ++i) {
            if (Has(ours, v[i])) { if (i < k.value.size()) v[i] = k.value[i]; }
            else if (i >= k.value.size() || !Same(v[i], k.value[i])) log(L"adapter " + k.sub + L": kept " + v[i] + L" (registered after the install)");
        }
        if (v == cur->value) continue;
        if (WriteMulti(t, k.sub, v)) { log(L"adapter " + k.sub + L" restored: " + Join(v)); registrationChanged = true; }
        else { log(L"adapter " + k.sub + L": cannot write the registry value"); ok = false; }
    }
    if (restart) *restart = registrationChanged;
    if (!ok) { log(L"rollback incomplete; the saved state is kept, run rollback again"); return false; }
    for (auto& f : files) DeleteFileW(Backup(t, f.name).c_str());
    DeleteFileW(StateFile(t).c_str());
    RemoveDirectoryW(t.stateDir.c_str());
    log(L"rolled back");
    LogWhenActive(registrationChanged, log);
    return true;
}

void Status(const Target& t, const std::vector<std::wstring>& files, const Log& log) {
    const std::vector<Adapter> ads = FindAdapters(t);
    if (ads.empty()) log(L"no Parallels display adapter found");
    for (auto& a : ads) log(L"adapter " + a.sub + L": " + Join(a.value));
    for (auto& name : files) {
        const std::wstring p = t.systemDir + L"\\" + name;
        std::vector<unsigned char> d;
        log(ReadFileAll(p, d) ? p + L": " + std::to_wstring(d.size()) + L" bytes" : p + L": not present");
    }
    log(ConfigFile(t) + (Exists(ConfigFile(t)) ? L": present" : L": not present"));
    log(Exists(StateFile(t)) ? L"rollback available" : L"no rollback state");
}

bool Registered(const Target& t, const std::wstring& layer) {
    const std::vector<Adapter> ads = FindAdapters(t);
    for (auto& a : ads)
        for (size_t i = 0; i < a.value.size(); ++i)
            if (!Same(a.value[i], layer)) return false;
    return !ads.empty();
}
bool CanRollback(const Target& t) { return Exists(StateFile(t)); }

} // namespace inst
