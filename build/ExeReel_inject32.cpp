/*
 * ExeReel_inject32.cpp - Minimal 32-bit helper to inject ExeReel_hook32.dll into a
 * suspended 32-bit target process using native 32-bit kernel32!LoadLibraryA.
 *
 * Usage: ExeReel_inject32.exe <pid> <dll_path>
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 3) return 1;
    DWORD pid = (DWORD)strtoul(argv[1], NULL, 10);
    const char *dll_path = argv[2];
    size_t len = strlen(dll_path) + 1;

    HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                               PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                               FALSE, pid);
    if (!hProc) return 2;

    void *remote_mem = VirtualAllocEx(hProc, NULL, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_mem) { CloseHandle(hProc); return 3; }

    if (!WriteProcessMemory(hProc, remote_mem, dll_path, len, NULL)) {
        VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return 4;
    }

    HMODULE hk32 = GetModuleHandleA("kernel32.dll");
    LPTHREAD_START_ROUTINE pLoadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(hk32, "LoadLibraryA");
    HANDLE hThread = CreateRemoteThread(hProc, NULL, 0, pLoadLib, remote_mem, 0, NULL);
    if (!hThread) {
        VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return 5;
    }

    WaitForSingleObject(hThread, 15000);
    CloseHandle(hThread);
    VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return 0;
}
