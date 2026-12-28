
#include <windows.h>
#include <stdint.h>

struct DelayDescriptor {
    DWORD attributes;
    DWORD name;
    DWORD moduleHandle;
    DWORD addressTable;
    DWORD nameTable;
    DWORD boundTable;
    DWORD unloadTable;
    DWORD timeStamp;
};

extern "C" IMAGE_DOS_HEADER __ImageBase;
extern "C" HMODULE WINAPI LoadPackagedLibrary(LPCWSTR, DWORD);

extern "C" __attribute__((used, section(".text$z"))) FARPROC WINAPI __delayLoadHelper2(const DelayDescriptor* descriptor, FARPROC* entry)
{
    auto* base = reinterpret_cast<uint8_t*>(&__ImageBase);
    auto* module = reinterpret_cast<HMODULE volatile*>(base + descriptor->moduleHandle);
    HMODULE library = *module;
    if (!library) {
        wchar_t name[64] = { };
        auto* narrow = reinterpret_cast<const char*>(base + descriptor->name);
        for (int i = 0; i < 63 && narrow[i]; ++i)
            name[i] = narrow[i];
        library = LoadPackagedLibrary(name, 0);
        if (!library)
            __fastfail(7);
        *module = library;
    }
    auto index = entry - reinterpret_cast<FARPROC*>(base + descriptor->addressTable);
    DWORD name = reinterpret_cast<const DWORD*>(base + descriptor->nameTable)[index];
    FARPROC function = GetProcAddress(library, (name & 0x80000000) ? reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(name & 0xffff)) : reinterpret_cast<LPCSTR>(base + name + 2));
    if (!function)
        __fastfail(7);
    *entry = function;
    return function;
}
