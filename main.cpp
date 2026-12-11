// External health trainer for Acquitted: Self-Defense VS The Braindead (single-player, x86).
//
// How the pointer chain was found (Cheat Engine):
//   1. Exact-value scans on health, taking damage between scans, until one address remained.
//   2. Generated a pointer map, relaunched the game, and rescanned across 3 launches.
//   3. Tested the ~12 surviving candidates and kept the chain that resolved every time:
//        [[["acquitted.exe" + 0x9D49D0] + 0x0C] + 0x94] + 0x310  ->  health (double)
//
// Controls:  F1 = toggle health freeze   END = quit
//
// Build as 32-bit to match the target, e.g.:
//   i686-w64-mingw32-g++ -O2 -static -municode main.cpp -o trainer.exe
//   or in Visual Studio, set the platform to x86.

#include <windows.h>
#include <tlhelp32.h>
#include <cstdint>
#include <cwchar>
#include <iostream>
#include <vector>

namespace {

constexpr wchar_t kProcessName[] = L"acquitted.exe";
constexpr uint32_t kBaseOffset   = 0x009D49D0;
const std::vector<uint32_t> kOffsets = { 0x0C, 0x94, 0x310 };  // last offset points at the value itself
constexpr double kFrozenHealth   = 999.0;
constexpr DWORD  kTickMs         = 50;

// The game is a 32-bit process, so pointers inside it are 4 bytes wide.
// That is why target addresses are uint32_t rather than uintptr_t.
using RemotePtr = uint32_t;

// Closes a Windows handle automatically when it goes out of scope.
class Handle {
public:
    explicit Handle(HANDLE h = nullptr) : h_(h) {}
    ~Handle() { if (valid()) CloseHandle(h_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return h_; }
private:
    HANDLE h_;
};

// Finds the process ID by executable name (sturdier than matching the window title).
DWORD FindProcessId(const wchar_t* exeName) {
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap.valid()) return 0;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snap.get(), &entry)) return 0;
    do {
        if (_wcsicmp(entry.szExeFile, exeName) == 0) return entry.th32ProcessID;
    } while (Process32NextW(snap.get(), &entry));
    return 0;
}

// Gets the module's load address at runtime, so the chain still works when the base moves (ASLR).
RemotePtr GetModuleBase(DWORD pid, const wchar_t* moduleName) {
    // SNAPMODULE32 also lists 32-bit modules if this trainer is ever built as 64-bit.
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
    if (!snap.valid()) return 0;

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Module32FirstW(snap.get(), &entry)) return 0;
    do {
        if (_wcsicmp(entry.szModule, moduleName) == 0)
            return static_cast<RemotePtr>(reinterpret_cast<uintptr_t>(entry.modBaseAddr));
    } while (Module32NextW(snap.get(), &entry));
    return 0;
}

// Reads exactly sizeof(T) bytes from the target. Fails on a partial or failed read.
template <typename T>
bool ReadRemote(HANDLE proc, RemotePtr address, T& out) {
    SIZE_T bytesRead = 0;
    return ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(address)),
                             &out, sizeof(T), &bytesRead) && bytesRead == sizeof(T);
}

template <typename T>
bool WriteRemote(HANDLE proc, RemotePtr address, const T& value) {
    SIZE_T bytesWritten = 0;
    return WriteProcessMemory(proc, reinterpret_cast<LPVOID>(static_cast<uintptr_t>(address)),
                              &value, sizeof(T), &bytesWritten) && bytesWritten == sizeof(T);
}

// Follows the pointer chain to the health address. Returns 0 if any link is null or unreadable,
// so a broken chain (menu screen, level load) never causes a write to a garbage address.
RemotePtr ResolveHealthAddress(HANDLE proc, RemotePtr moduleBase) {
    RemotePtr address = 0;
    if (!ReadRemote(proc, moduleBase + kBaseOffset, address) || address == 0) return 0;

    for (size_t i = 0; i + 1 < kOffsets.size(); ++i) {
        if (!ReadRemote(proc, address + kOffsets[i], address) || address == 0) return 0;
    }
    return address + kOffsets.back();
}

// True once per key press (ignores the key being held down).
bool KeyPressed(int vk, bool& wasDown) {
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool pressed = down && !wasDown;
    wasDown = down;
    return pressed;
}

}  // namespace

int wmain() {
    const DWORD pid = FindProcessId(kProcessName);
    if (pid == 0) {
        std::wcout << L"Start the game first (" << kProcessName << L" not found).\n";
        return 1;
    }

    // Least privilege: only the rights needed to read/write memory and to detect when the game exits.
    constexpr DWORD kAccess = PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | SYNCHRONIZE;
    Handle proc(OpenProcess(kAccess, FALSE, pid));
    if (!proc.valid()) {
        std::wcout << L"OpenProcess failed (error " << GetLastError() << L").\n";
        return 1;
    }

    const RemotePtr moduleBase = GetModuleBase(pid, kProcessName);
    if (moduleBase == 0) {
        std::wcout << L"Could not find the module base address.\n";
        return 1;
    }

    std::wcout << L"Attached to PID " << pid << L", module base 0x" << std::hex << moduleBase << std::dec
               << L"\nF1 = toggle health freeze, END = quit\n";

    bool frozen = false, f1Down = false, endDown = false;
    while (true) {
        // Stop if the game has closed.
        if (WaitForSingleObject(proc.get(), 0) == WAIT_OBJECT_0) {
            std::wcout << L"Game closed.\n";
            break;
        }
        if (KeyPressed(VK_END, endDown)) break;
        if (KeyPressed(VK_F1, f1Down)) {
            frozen = !frozen;
            std::wcout << L"Health freeze " << (frozen ? L"ON" : L"OFF") << L"\n";
        }

        if (frozen) {
            // Resolve the chain every tick, because the player object can be reallocated
            // (respawn, level change) and the old address would go stale.
            const RemotePtr healthAddr = ResolveHealthAddress(proc.get(), moduleBase);
            double health = 0.0;
            if (healthAddr != 0 && ReadRemote(proc.get(), healthAddr, health) && health < kFrozenHealth) {
                WriteRemote(proc.get(), healthAddr, kFrozenHealth);
            }
        }
        Sleep(kTickMs);
    }
    return 0;  // the Handle destructor closes the process handle
}