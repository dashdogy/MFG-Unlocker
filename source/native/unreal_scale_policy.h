#pragma once
// dlssquality.2: where Unreal Engine keeps r.ScreenPercentage, told from the engine's own code. Pure: byte ranges in,
// addresses out, so tests/ampere_runtime (dlss_quality_tests.cpp) checks it without a game.
//
// The engine declares the variable as a static object:
//     static TAutoConsoleVariable<float> CVarScreenPercentage(TEXT("r.ScreenPercentage"), ...);
// Its initializer loads the name's address into rdx and the static object's into rcx. The object holds three pointers:
// its vtable, the console variable (on the heap) and the variable's value, which Unreal took from the variable's own
// AsVariableFloat. The value is there twice, the game thread's copy and the render thread's (TConsoleVariableData).
//
// AsVariableFloat of a float variable is "lea rax,[rcx+offset]; ret", and its neighbours in the vtable, AsVariableInt
// and AsVariableString, return null. So the variable's class says where the value lies, in every engine version
// (Subnautica 2, Unreal 5: slot 14, +0x50, in an object of 0x58 bytes), and the static object's third pointer has to
// be that very place. Two independent ways to one address, or the mod leaves the variable alone.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace unreal_scale_policy
{
struct Bytes
{
    const uint8_t* data = nullptr;
    size_t size = 0;
};

// A UTF-16 text with its terminating zero, not the tail of a longer one. Calls visit(offset).
template <class Visit>
void FindText(Bytes range, const wchar_t* text, size_t characters, Visit visit)
{
    const size_t bytes = (characters + 1) * sizeof(wchar_t);
    if (characters < 4 || range.size < bytes) return;
    uint64_t head = 0;
    std::memcpy(&head, text, sizeof(head));
    for (size_t at = 0; at <= range.size - bytes; at += 2)
    {
        uint64_t word = 0;
        std::memcpy(&word, range.data + at, sizeof(word));
        if (word != head || std::memcmp(range.data + at, text, bytes) != 0) continue;
        if (at >= 2 && (range.data[at - 2] || range.data[at - 1])) continue;
        visit(at);
    }
}

// "lea rdx,[rip+disp32]": the second argument of a call, the variable's name. Calls visit(offset, target), where the
// target counts from the range's start.
template <class Visit>
void FindNameLoads(Bytes code, Visit visit)
{
    if (code.size < 7) return;
    for (size_t at = 0; at <= code.size - 7; ++at)
    {
        uint32_t word = 0;
        std::memcpy(&word, code.data + at, sizeof(word));
        if ((word & 0xFFFFFFu) != 0x158D48u) continue;
        int32_t displacement = 0;
        std::memcpy(&displacement, code.data + at + 3, sizeof(displacement));
        visit(at, static_cast<int64_t>(at) + 7 + displacement);
    }
}

// Every "lea r64,[rip+disp32]" in a function's bytes. Calls visit(target), counted from the range's start.
template <class Visit>
void FindLoads(Bytes code, Visit visit)
{
    if (code.size < 7) return;
    for (size_t at = 0; at <= code.size - 7; ++at)
    {
        if ((code.data[at] & 0xFB) != 0x48 || code.data[at + 1] != 0x8D || (code.data[at + 2] & 0xC7) != 0x05) continue;
        int32_t displacement = 0;
        std::memcpy(&displacement, code.data + at + 3, sizeof(displacement));
        visit(static_cast<int64_t>(at) + 7 + displacement);
    }
}

// The first bytes of a vtable's functions.
inline constexpr size_t kCodeBytes = 8;
struct Function { uint8_t code[kCodeBytes]{}; };

constexpr bool ReturnsNull(const Function& function) noexcept
{
    // xor eax,eax (either encoding); ret
    return (function.code[0] == 0x33 || function.code[0] == 0x31) && function.code[1] == 0xC0 && function.code[2] == 0xC3;
}

// "lea rax,[rcx+offset]; ret": the offset, or -1.
inline int32_t ReturnsMember(const Function& function) noexcept
{
    const uint8_t* const code = function.code;
    if (code[0] != 0x48 || code[1] != 0x8D) return -1;
    if (code[2] == 0x41 && code[4] == 0xC3) return code[3] < 0x80 ? code[3] : -1;
    int32_t offset = 0;
    std::memcpy(&offset, code + 3, sizeof(offset));
    return code[2] == 0x81 && code[7] == 0xC3 && offset > 0 && offset < 0x400 ? offset : -1;
}

// The same holds for an int32 variable, whose AsVariableInt has AsVariableBool and AsVariableFloat beside it.
// Where a variable keeps its value pair, from its class: the one function that returns a member's address between
// two that return null. -1: none, more than one, or not a place an eight-byte pair can be exchanged at.
inline int32_t ValueOffset(const Function* functions, size_t count) noexcept
{
    int32_t found = -1;
    for (size_t slot = 1; slot + 1 < count; ++slot)
    {
        const int32_t offset = ReturnsMember(functions[slot]);
        if (offset < 0 || !ReturnsNull(functions[slot - 1]) || !ReturnsNull(functions[slot + 1])) continue;
        if (found >= 0) return -1;
        found = offset;
    }
    return found >= 24 && (found & 7) == 0 ? found : -1;
}

// The static object: its vtable, the variable, and the variable's value.
struct AutoVariable
{
    uint64_t vtable = 0, variable = 0, value = 0;
};

// r.ScreenPercentage: 0 or less is "not set" (the engine renders at its own default), 400 its largest use.
constexpr bool Plausible(float percent) noexcept { return percent >= -1.0f && percent <= 400.0f; }

// r.SceneRenderTargetResizeMethod: 0 the engine's buffers follow the render size, which "can cause stalls when size
// changes e.g. ScreenPercentage" (its help text), 1 the screen's size, 2 the largest size so far, "least prone to
// allocation stalls".
constexpr int32_t kBuffersKeepLargest = 2;
constexpr bool PlausibleMethod(int32_t method) noexcept { return method >= 0 && method <= 4; }
}
