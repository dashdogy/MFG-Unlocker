#pragma once
// hiddenimports.1: a protected engine DLL, as Far Cry 5's FC_m64.dll is one. ProtectEngine does to a copy of
// EngineHiddenFixture.dll what a protector does to the engine: the PE header gets an import table that names
// KERNEL32.dll only, and the DLL fills the other rows of its own table when it is loaded (engine_lookup_fixture.cpp).
#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

enum class Protection : uint32_t
{
    eNone,            // as the linker made it
    eFilled,          // the table is filled with the entries themselves
    eExecutablePage,  // the same, and its page is left writable and executable
    eOwnStub,         // the factory slot holds a function of the DLL's own, as a protector that hides its calls leaves it
    eNotFilled,       // nobody fills it
};

// Written by ProtectEngine, read by the DLL.
struct HiddenTable
{
    char marker[16];
    uint32_t table;                      // the engine's own import table
    Protection protection;
    IMAGE_IMPORT_DESCRIPTOR listed[2];   // the one the header names
};

inline bool ProtectEngine(const wchar_t* from, const wchar_t* to, Protection protection)
{
    std::vector<char> image;
    {
        std::ifstream file(from, std::ios::binary);
        image.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    if (image.size() < 0x1000) return false;
    char* const base = image.data();
    auto* const nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* const sections = IMAGE_FIRST_SECTION(nt);
    const unsigned count = nt->FileHeader.NumberOfSections;
    const auto at = [&](uint32_t rva) -> char* {
        for (unsigned i = 0; i < count; ++i)
            if (rva >= sections[i].VirtualAddress && rva - sections[i].VirtualAddress < sections[i].SizeOfRawData)
                return base + sections[i].PointerToRawData + (rva - sections[i].VirtualAddress);
        return nullptr;
    };
    HiddenTable* hidden = nullptr;
    uint32_t hiddenRva = 0;
    for (unsigned i = 0; i < count && !hidden; ++i)
    {
        if (!(sections[i].Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
        for (uint32_t offset = 0; offset + sizeof(HiddenTable) <= sections[i].SizeOfRawData; offset += 4)
            if (!memcmp(base + sections[i].PointerToRawData + offset, "MFG_HIDDEN_TABL", 16))
            {
                hidden = reinterpret_cast<HiddenTable*>(base + sections[i].PointerToRawData + offset);
                hiddenRva = sections[i].VirtualAddress + offset;
                break;
            }
    }
    IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    auto* const rows = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(at(directory.VirtualAddress));
    if (!hidden || !rows) return false;
    for (auto* row = rows; row->Name; ++row)
        if (const char* library = at(row->Name); library && !_stricmp(library, "KERNEL32.dll")) hidden->listed[0] = *row;
    if (!hidden->listed[0].Name) return false;
    hidden->table = directory.VirtualAddress;
    hidden->protection = protection;
    directory.VirtualAddress = hiddenRva + uint32_t(offsetof(HiddenTable, listed));
    directory.Size = sizeof(hidden->listed);
    std::ofstream file(to, std::ios::binary | std::ios::trunc);
    file.write(image.data(), std::streamsize(image.size()));
    file.close();
    return file.good();
}
