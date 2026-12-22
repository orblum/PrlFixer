// Install / rollback logic of PrlFixer-setup.exe, kept apart from main.cpp so that
// test.cpp can run it against a scratch registry key and scratch folders.
//
// Install copies the payload DLLs into the system folder and registers the first one
// as the D3D10/11 user-mode driver of every Parallels display adapter; rollback
// restores what was there before. Nothing depends on which names were registered
// before (the Parallels driver, an earlier version, another program's layer):
//   * registry: rollback puts back only the entries that still name our layer, so a
//     change another program made afterwards is kept;
//   * files: only the payload files are ever written or deleted; other DLLs are left alone;
//   * the kernel reads the registration only when the display adapter starts, so the
//     DLLs registered before a change stay loaded until Windows restarts. Such a file of
//     ours is not deleted at once but at the next restart, and placing it again
//     (reinstall, rollback) cancels that.
#pragma once
#include <windows.h>
#include <functional>
#include <string>
#include <vector>

namespace inst {

struct Target {
    HKEY root;                  // HKEY_LOCAL_MACHINE
    std::wstring classKey;      // display adapter class key under root
    std::wstring systemDir;     // where the D3D runtime looks for user-mode drivers
    std::wstring configDir;     // fix.txt (switches of the registered layer)
    std::wstring stateDir;      // rollback data
    std::function<bool(const std::wstring&)> deleteAtReboot;     // schedule a file for deletion at the next restart
    std::function<void(const std::wstring&)> cancelDeleteAtReboot;
};
struct Payload {
    std::wstring name;                 // file name in systemDir
    std::vector<unsigned char> data;
};
using Log = std::function<void(const std::wstring&)>;

Target Default();

// Saves the current state to stateDir (an earlier install's state is kept), then copies the DLLs
// to systemDir, registers dlls[0] and creates fix.txt. *restart: the registration
// changed, so it takes effect after Windows restarts.
bool Install(const Target& t, const std::vector<Payload>& dlls, const Log& log, bool* restart = nullptr);
// Restores the state from before the first Install and deletes it.
bool Rollback(const Target& t, const Log& log, bool* restart = nullptr);
void Status(const Target& t, const std::vector<std::wstring>& files, const Log& log);
// Every Parallels adapter has `layer` as its D3D10/11 drivers.
bool Registered(const Target& t, const std::wstring& layer);
bool CanRollback(const Target& t);

} // namespace inst
