// router.1: where the pieces of a DLSS or Ray Reconstruction network's graphics memory go when two of them take turns on one workspace.
// The rows are what DLSS 310's networks asked for on an RTX 4080 with a 3840x2160 output on 24 Dec 2026, in their order.
#include "dlss_memory_policy.h"

#include <iostream>
#include <string>
#include <vector>

namespace
{
using namespace dlss_memory;
unsigned checks = 0, failures = 0;
void Check(bool ok, const std::string& text)
{
    ++checks;
    failures += !ok;
    std::cout << (ok ? "PASS " : "FAIL ") << text << '\n';
}
constexpr uint64_t Megabytes(double value) { return static_cast<uint64_t>(value * 1048576.0); }
Piece Image(uint64_t width, uint32_t height, uint32_t format, double megabytes) { return {false, width, height, format, Megabytes(megabytes)}; }
Piece Buffer(double megabytes) { return {true, Megabytes(megabytes), 1, 0, Megabytes(megabytes)}; }
// "s3" shared slot 3, "o4" its own slot 4, "-" left to the network.
std::string Places(Order& order, const std::vector<Piece>& pieces)
{
    std::string text;
    for (const Piece& piece : pieces)
    {
        const Place place = order.Next(piece);
        if (!text.empty()) text += ' ';
        text += place.kind == Place::Kind::eNone ? "-" : (place.kind == Place::Kind::eShared ? "s" : "o") + std::to_string(place.slot);
    }
    return text;
}
std::vector<Piece> RowOf(uint64_t width, uint32_t height, double four, double eight, double buffer)
{
    return {Image(5760, 3240, kFormatHalf4, 146.25), Image(5760, 3240, kFormatHalf4, 146.25), Image(width, height, kFormatSigned4, four),
        Image(width, height, kFormatHalf4, eight), Image(width, height, kFormatHalf4, eight), Image(width, height, kFormatHalf2, four),
        Image(width, height, kFormatHalf2, four), Image(width, height, kFormatByte4, four), Image(width, height, kFormatByte4, four),
        Image(width, height, kFormatHalf4, eight), Buffer(buffer)};
}
void RayReconstructionCases()
{
    Order order(true, 3840);
    const std::vector<Piece> made{Image(5760, 3240, kFormatHalf4, 146.25), Image(5760, 3240, kFormatHalf4, 146.25), Image(2880, 1620, kFormat10Bit, 18.31),
        Image(1440, 810, kFormat10Bit, 4.94), Image(2534, 1426, kFormatSigned4, 14.94), Image(2534, 1426, kFormatHalf4, 29.75),
        Image(2534, 1426, kFormatHalf4, 29.75), Buffer(0.06), Image(2534, 1426, kFormatHalf2, 14.94), Image(2534, 1426, kFormatHalf2, 14.94),
        Image(1, 1, 54, 0.06), Image(2534, 1426, kFormatByte4, 14.94), Image(2534, 1426, kFormatByte4, 14.94), Image(2534, 1426, kFormatHalf4, 29.75),
        Buffer(203.94)};
    Check(Places(order, made) == "o0 o1 o2 s0 o3 o4 o5 - s3 s4 - s5 s6 s7 s1", "Ray Reconstruction: its past and the workspace, small ones left alone");
    const std::string again = "o0 o1 o3 o4 o5 s3 s4 s5 s6 s7 s1";
    Check(Places(order, RowOf(2342, 1318, 12.69, 25.19, 151.81)) == again, "a new size asks for the row again and gets the same places");
    Check(Places(order, RowOf(1920, 1080, 8.44, 16.88, 98.0)) == again, "and so does the next one");
    Check(Places(order, RowOf(2534, 1426, 14.94, 29.75, 203.94)) == again, "and the first size when it comes back");
}
// What a network that was released left goes to the next one, which asks for the rest only.
void LeftOverCases()
{
    const std::vector<Piece> row = RowOf(2342, 1318, 12.69, 25.19, 151.81);
    const std::vector<Piece> rest(row.begin() + 2, row.end());
    Order all(true, 3840);
    Check(Places(all, rest) == "o3 o4 o5 s3 s4 s5 s6 s7 s1" && all.Known(), "a third network, which got the large ones and the small ones from the first");
    Check(Places(all, RowOf(1920, 1080, 8.44, 16.88, 98.0)) == "o0 o1 o3 o4 o5 s3 s4 s5 s6 s7 s1", "and at a new size it asks for them all");
    Order pair(true, 3840);
    std::vector<Piece> some{Image(2880, 1620, kFormat10Bit, 18.31), Image(1440, 810, kFormat10Bit, 4.94)};
    some.insert(some.end(), rest.begin(), rest.end());
    Check(Places(pair, some) == "o2 s0 o3 o4 o5 s3 s4 s5 s6 s7 s1", "one that got the large ones only");
    Order again(true, 3840);
    Places(again, row);
    Check(Places(again, rest) == "o3 o4 o5 s3 s4 s5 s6 s7 s1" && again.Known(), "a new size without the large ones");
    // One of the render size can not be missing: what comes after it would be taken for another one.
    Order gap(true, 3840);
    std::vector<Piece> without = rest;
    without.erase(without.begin() + 1);
    Check(Places(gap, without) == "o3 o4 - - - - - -" && !gap.Known(), "but not one of the render size");
}
void DlssCases()
{
    const std::vector<Piece> l{Image(5760, 3240, kFormatHalf4, 146.25), Image(5760, 3240, kFormatHalf4, 146.25), Buffer(71.25),
        Image(2880, 1620, kFormat10Bit, 18.31), Image(2560, 1440, kFormatSigned4, 15), Image(2560, 1440, kFormatHalf2, 15), Image(2560, 1440, kFormatHalf2, 15),
        Image(2560, 1440, kFormatHalf2, 15), Image(2560, 1440, kFormatHalf2, 15), Image(2560, 1440, kFormatByte4, 15), Image(2560, 1440, kFormatByte4, 15),
        Image(2560, 1440, kFormatHalf4, 30), Buffer(112.5)};
    Order first(false, 3840);
    Check(Places(first, l) == "- - s1 - - - - s3 s4 s5 s6 s7 s2", "DLSS L at 66 %");
    std::vector<Piece> low = l;
    low.pop_back();
    for (Piece& piece : low) if (piece.width == 2560) { piece.width = 1728; piece.height = 972; piece.bytes = piece.bytes * 45 / 100; }
    Order second(false, 3840);
    Check(Places(second, low) == "- - s1 - - - - s3 s4 s5 s6 s7", "DLSS L below 50 %: without the second buffer");
    std::vector<Piece> m = l;
    m.insert(m.begin() + 4, Image(2560, 1440, kFormatSigned4, 15));
    Order third(false, 3840);
    Check(Places(third, m) == "- - s1 - - - - - s3 s4 s5 s6 s7 s2", "DLSS M: one more image of its past");
    Order fourth(false, 3840);
    Check(Places(fourth, {Image(7680, 4320, 54, 63.75), Image(7680, 4320, 54, 63.75), Image(3840, 2160, kFormatHalf4, 63.75), Image(3840, 2160, kFormatHalf4, 63.75),
        Image(960, 544, kFormatHalf4, 4.69), Buffer(39.88), Buffer(3.44)}) == "- - - - - s1 -", "DLSS K: only its buffer; not its small image, not what it knows");
}
void OtherCases()
{
    Order none;
    Check(none.Next(Buffer(200)).kind == Place::Kind::eNone, "nothing is known: nothing is placed");
    Order order(true, 3840);
    Check(order.Next(Image(2534, 1426, 61, 14.94)).kind == Place::Kind::eNone, "a format that no network asked for is left to it");
    // Another version of DLSS: whatever comes after the first piece that is not in the row is the network's own, and stays so.
    Order odd(true, 3840);
    const std::vector<Piece> row = RowOf(2534, 1426, 14.94, 29.75, 203.94);
    std::vector<Piece> other{Image(5760, 3240, kFormatHalf4, 146.25), Image(5760, 3240, kFormatHalf4, 146.25), Image(2880, 1620, kFormat10Bit, 18.31),
        Image(2534, 1426, kFormatSigned4, 14.94)};
    other.insert(other.end(), row.begin(), row.end());
    Check(Places(odd, other) == "o0 o1 o2 o3 - - - - - - - - - - -" && !odd.Known(), "a row that is not known: nothing more of it is placed");
    // A row that breaks off is not begun again.
    Order broken(true, 3840);
    Check(Places(broken, {row[0], row[1], Image(2880, 1620, kFormat10Bit, 18.31), row[0]}) == "o0 o1 o2 -" && !broken.Known(), "nor is one that begins anew too soon");
    // Without the buffer at its end, as at a size other than the one it is made for.
    Order twice(true, 3840);
    std::vector<Piece> made{Image(5760, 3240, kFormatHalf4, 146.25), Image(5760, 3240, kFormatHalf4, 146.25), Image(2880, 1620, kFormat10Bit, 18.31),
        Image(1440, 810, kFormat10Bit, 4.94)};
    made.insert(made.end(), row.begin() + 2, row.end());
    Check(Places(twice, made) == "o0 o1 o2 s0 o3 o4 o5 s3 s4 s5 s6 s7 s1", "the row it is made with");
    std::vector<Piece> shorter = RowOf(2227, 1253, 10.94, 21.81, 131.25);
    shorter.pop_back();
    Check(Places(twice, shorter) == "o0 o1 o3 o4 o5 s3 s4 s5 s6 s7" && Places(twice, row) == "o0 o1 o3 o4 o5 s3 s4 s5 s6 s7 s1" && twice.Known(), "then one without the buffer, and one with it");
    const Place grows{Place::Kind::eShared, 3, true}, stays{Place::Kind::eShared, 0, false};
    const uint64_t half = 1920ull * 1080, large = 2560ull * 1440, bytes = Megabytes(8.44);
    Check(RoomOf(grows, bytes, half, large) >= Megabytes(15), "room for the largest size to come");
    Check(RoomOf(grows, bytes, half, large) % 65536 == 0, "in whole pages");
    Check(RoomOf(grows, bytes, large, half) == (bytes + 65535) / 65536 * 65536, "no more than itself at the largest size");
    Check(RoomOf(stays, bytes, half, large) == (bytes + 65535) / 65536 * 65536, "nor for one that does not grow");
    Check(RoomOf(grows, bytes, 0, large) >= bytes, "and at least itself when the size is not known");
}
}

int main()
{
    RayReconstructionCases();
    LeftOverCases();
    DlssCases();
    OtherCases();
    std::cout << checks - failures << '/' << checks << " checks passed\n";
    return failures ? 1 : 0;
}
