#include "compose_layout.hlsli"

// movers.17 (live_compose.cpp, movers.h): the motion of what moves of itself. The composer gives a place without a vector of the
// game's the camera's motion, which is right for what stands still and for nothing else: a crate that slides, a figure that
// walks, the one a third-person camera follows were 3 to 18 pixels off (motiontests.1). And a game may write vectors that lack
// the camera's part (Subnautica's plants). After the composer has written a frame's motion, these passes ask the picture where
// that motion does not explain it, look there for one that does, and write it over the composer's.
//
// Everything runs on a reduced picture of 640 texels across at most ("texels" below; motions are counted in them), so the work
// is the same at any resolution. A vector the game wrote is only ever exchanged for the camera's motion, or given the camera's part:
// what is searched for in the picture is never as exact as one that is right. One that says what the camera does is not looked at.
//   MoverPrepareCS  the reduced luma, and how near each texel is. Both are kept for the next frame.
//   MoverJudgeCS    for every tile of 6 x 6 texels: whether the composed motion explains its surroundings (16 x 16).
//   MoverSeekCS     the search, for one tile of every block of 2 x 2, the one the composed motion explains worst: nothing, the camera's
//                   motion, the game's vector with the camera's added, what was found there a frame ago, a fit from the best of those,
//                   and a few far guesses.
//   MoverSpreadCS   twice, for those tiles: what the blocks around have now, a change, and a fit of the motion to the picture.
//   MoverSettleCS   for those tiles: what the blocks around agree on, and two fits over 32 x 32 texels.
//   MoverTakeCS     every tile the composed motion does not explain: the best of what the blocks around it found, with one fit of its
//                   own. Then whether it moves by itself. A thing that moves is larger than a tile and one motion holds for much of it
//                   (below), so this finds nearly what a search at every tile did, for less than half the work.
//   MoverFillCS     first: a tile that moves as none beside it on its surface does, was a chance match, and one whose motion is only
//                   somewhat better than the composed one moves when a clear one beside it says the same. Then twice: a tile
//                   nothing can be said of (what was hidden, or outside the picture) goes with its surface.
//   MoverPickCS     for every texel near a tile that moves: its own choice between the composed motion and what the tiles of its
//                   surface found, by the 5 x 5 texels around it. And what the composer wrongly left without a motion gets the
//                   camera's (Unfounded).
//   MoverTidyCS     twice: neighbours on the same surface agree. Where most of them move by themselves the texel does too, and one
//                   that is alone with it does not.
//   MoverApplyCS    the output: each pixel takes the motion of the texels of its own surface.
//
// A tile's motion is no single vector (Model): it changes across the tile, and with the depth. Seen from the camera a solid thing
// that moves and turns does just that: one such model held for the whole of a walking figure to a pixel, 35 % of it without the
// depth. So a tile's model is right beyond the tile, and for the side of a thing that was not to be seen a frame ago.
//
// What a motion costs at a place (8-bit luma steps): the mean difference between this picture and the last one where the motion
// leads. Three things are taken out of it. The light: on what turns, the light stays where it is while the surface moves, so the
// brightness may differ by a share that changes across the place (Lit), of which a quarter is added. What lies on another surface:
// only samples as near as the place count (OWN_SURFACE). And what one sample can say: CAP steps at most, for what an arm hid a
// frame ago has nothing to be compared with. Samples from outside the picture do not count at all. To it comes up to DEPTH_STEPS where the last frame's depth there was another than this
// surface's. By this the best motion is chosen (while it is looked for, by half the samples and a mean square, which needs no second
// look at them: QuickCost). Whether it is taken is asked without the light and the cap (PlainCost).
//
// The composed motion is judged by what it foresees (GivenCost): a place it says was hidden, or outside the picture, cannot be
// found again, and that is no word against it. And by the depth (Verdict): the camera's motion says how near a still surface was a
// frame ago. Where something further off was to be seen there, it was not where it should have been, so it moved, whatever the
// picture says; no still place of the test scene was ever taken for such a one. That holds while the camera is right: when too
// much of the picture seems to have moved the depth has no say (Trusted). A zero nobody wrote is held to less: the composer leaves
// what stands still on the screen without a motion (compose.hlsl StaysPut, CarriedLight), and the limbs of the figure in front do
// not stand still.
cbuffer Frame : register(b0)
{
    uint4 size;       // the reduced picture's width, height; the tiles'
    uint4 full;       // the output's width, height; the luma's
    float4 scale;     // xy: output pixels to a texel; zw: the picture's own jitter step (compose.hlsl JitterStep), in texels
    uint4 state;      // x: luma texels to a texel; y: the depth is reversed; z: the frame before left tiles; w: the frame's number
    uint4 also;       // x: write the presented image's way up too; y: the game's vectors are there, and its bit 1: a stored x of 0 is
                      // nothing written, bit 2: their rows are mirrored, from bit 3 on: compose.hlsl Moved's curve
    uint4 given;      // the game's vectors: width, height, and where they begin in their texture
    float4 decode;    // and how they are stored: the bias, and output pixels to one
};
cbuffer Round : register(b1)
{
    uint turn;        // which time a pass runs that runs more than once, from 0
};
Texture2D<float> lumaNow : register(t0);
Texture2D<float> depth : register(t1);          // as the composer wrote it, the output's size
Texture2D<float2> draft : register(t2);         // the composed motion, in output pixels
Texture2D<float> shadeNow : register(t3);
Texture2D<float> shadeBefore : register(t4);
Texture2D<float> nearNow : register(t5);
Texture2D<float> nearBefore : register(t6);
Texture2D<float4> tilesIn : register(t7);       // xy: motion; z: from MoverJudgeCS what another has to cost at most to count (0: the
                                                // composed one explains it), from MoverTakeCS on STANDS, MOVES or UNKNOWN; w: what it
                                                // costs, and at the end 1 where a tile in reach of its texels moves
Texture2D<float4> choiceIn : register(t8);      // xy: motion; z: 0 the composed one, 1 one found, GIVEN_BACK the camera's; w: below 0, its neighbours have no
                                                // say in it, else the depth's verdict
ByteAddressBuffer models : register(t9);        // the composer's fill buffer: the frame's camera
Texture2D<float4> vectors : register(t10);      // the game's, as it stored them
Texture2D<uint4> turnsIn : register(t11);       // beside tilesIn, or beside choiceIn: the rest of the model (PackTurn)
Texture2D<float4> keysIn : register(t12);       // of the blocks: xy: motion; z: 0 none, else 1 and which of the block's four tiles it is of;
                                                // w: what it costs. For MoverSeekCS the frame before's tiles
Texture2D<uint4> keyTurnsIn : register(t13);
RWTexture2D<float> shadeOut : register(u0);
RWTexture2D<float> nearOut : register(u1);
RWTexture2D<float4> tilesOut : register(u2);    // or the blocks'
RWTexture2D<float4> choiceOut : register(u3);
RWTexture2D<float2> motionOut : register(u4);
RWTexture2D<float2> motionScreenOut : register(u5);
RWTexture2D<uint4> turnsOut : register(u6);
RWByteAddressBuffer tally : register(u7);       // tiles that by the depth stand still, and that moved
SamplerState linearClamp : register(s0);

#define TILE 6
#define CLOSE 5            // a texel's, every texel
#define CLOSE_SAMPLES 25u
#define GUESSES 4u         // the far ones
#define BLOCK 2            // tiles each way that share a search
#define CAP 9.0
#define CLOSE_CAP 8.0
#define FLAG_STEPS 4.0     // a composed motion that costs no more explains the picture
#define FORESEEN_STEPS 6.0 // the most the composed motion costs where it says the place was not to be seen
#define DEPTH_STEPS 12.0
#define DEPTH_SHARE 0.10   // of a surface's nearness: another surface
#define MEAN_SHARE 0.25
#define FEW_STEPS 0.5      // what a single sample's word costs: at a rim few lie on the surface, and those agree with anything
#define BETTER 0.60        // another motion has to cost at most this share of the composed one's
#define BETTER_EXACT 0.20  // and this, where the last depth is just what the camera's motion foresees
#define BETTER_STEPS 3.0   // and so many steps less
#define LEFT_FLAG 1.0      // the same three for a zero nobody wrote
#define LEFT_BETTER 0.85
#define LEFT_STEPS 0.75
#define MOVED_BETTER 0.85  // where the depth says it moved, a tile's motion has to cost at most this share, and so much
#define MOVED_STEPS 8.0
#define MAYBE_BETTER 0.95  // a motion that is somewhat better than the composed one
#define MAYBE_STANDING 0.80 // the same where the depth says the place stood
#define MAYBE_STEPS 0.5
#define MAYBE_LEFT_STEPS 0.25
#define SURE_STEPS 2.5     // a motion that costs no more needs one tile beside it to agree, others three
#define AMONG_BETTER 0.85  // a texel among tiles that move
#define AMONG_STEPS 1.0
#define AMONG_LEFT_BETTER 0.95
#define AMONG_LEFT_STEPS 0.25
#define EXACT_SHARE 0.004
#define NEARER_SHARE 0.06  // nearer than foreseen by more is another thing, which hid the place
#define LEAST_NEARNESS 5e-4
#define OUTSIDE_STEPS 20.0
#define LEAST_INSIDE 0.1   // of the samples: with fewer from inside the picture there is nothing to go by
#define ENOUGH_STEPS 4.0   // a motion that costs no more is not guessed past
#define HIDDEN_BETTER 0.30 // a motion of its own where the camera says the place was hidden: at most this share
#define AGREES 1.0         // texels: two tiles say the same
#define OWN_REACH 0.25     // a composed motion this far off the camera's is not the camera's
#define REACH_SHARE 0.055  // of the picture's width: how far off a far guess is
#define SAME_SURFACE 0.03
#define OWN_SURFACE 0.06
#define SAME_PLANE 0.01    // two tiles are one surface where each one's slope leads to the other's nearness
#define TEXEL_PLANE 0.015
#define SETTLE_BETTER 1.3  // what the tiles around say, and a fit over more of the picture, may cost so much more on the tile itself
#define MOST_TURN 0.35

#define VERDICT_NONE 0u
#define VERDICT_STANDS 1u
#define VERDICT_MOVED 2u
#define VERDICT_HIDDEN 3u
#define VERDICT_OUTSIDE 4u
#define VERDICT_NEARER 5u  // by little: it moved, or something close to it had hidden the place
#define VERDICT_LEFT 6u    // no word of the depth's: the composer left it without a motion
#define UNKNOWN 0.0
#define STANDS 1.0
#define MOVES 2.0
#define MAYBE 3.0          // until the tiles beside it are asked
#define GIVEN_BACK 2.0
#define GIVEN_STEPS 2.0    // a place without a motion that costs no more does stand still on the screen
#define GIVEN_REACH 0.5    // texels: a camera's motion worth giving

float NearnessOf(float stored)
{
    return state.y != 0u ? stored : 1.0 - stored;
}
int2 Inside(int2 texel)
{
    return clamp(texel, int2(0, 0), int2(size.xy) - 1);
}
// The output pixel in the middle of a texel.
uint2 Middle(int2 texel)
{
    return min(uint2((float2(texel) + 0.5) * scale.xy), full.xy - 1u);
}
float2 DraftAt(int2 texel)
{
    return draft.Load(int3(Middle(texel), 0)) / scale.xy;
}
// What the game wrote there, as a motion (compose.hlsl StoredAsWritten, StoredEmpty, Moved). False: nothing.
bool Wrote(int2 texel, out float2 motion)
{
    motion = float2(0.0, 0.0);
    if (also.y == 0u)
        return false;
    uint2 source = min(((Middle(texel) * 2u + 1u) * given.xy) / (full.xy * 2u), given.xy - 1u);
    if ((also.y & 4u) != 0u)
        source.y = given.y - 1u - source.y;
    const float2 stored = vectors.Load(int3(source + given.zw, 0)).xy;
    if (stored.x == 0.0 && ((also.y & 2u) != 0u || stored.y == 0.0))
        return false;
    float2 value = stored - decode.xy;
    if ((also.y >> 3u) == 1u)
        value *= abs(value);
    else if ((also.y >> 3u) == 2u)
    {
        const float2 large = abs(value), squared = 4.0 * large * large;
        value = sign(value) * lerp(large * 4.830047 - 1.415024, squared * squared, step(large, 0.33437));
    }
    motion = value * decode.zw / scale.xy;
    return true;
}

[numthreads(8, 8, 1)]
void MoverPrepareCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y)
        return;
    if (id.x == 0u && id.y == 0u)
        tally.Store2(0u, uint2(0u, 0u));
    float total = 0.0;
    [loop] for (uint y = 0u; y < state.x; ++y)
    {
        [loop] for (uint x = 0u; x < state.x; ++x)
            total += lumaNow.Load(int3(min(id.xy * state.x + uint2(x, y), full.zw - 1u), 0));
    }
    shadeOut[id.xy] = total / float(state.x * state.x);
    nearOut[id.xy] = NearnessOf(depth.Load(int3(Middle(int2(id.xy)), 0)));
}

// The camera's motion of a still point under `texel` that is `nearness` near, and how near it was a frame ago. False: the
// composer had no camera this frame, or the point has no place in front of the last one.
#define FILL_ON ((COUNTS_WORD + 6u) * 4u)
bool CameraAt(int2 texel, float nearness, out float2 motion, out float expected)
{
    motion = float2(0.0, 0.0);
    expected = nearness;
    if (models.Load(FILL_ON) == 0u)
        return false;
    float m[11];
    [unroll] for (uint k = 0u; k < 11u; ++k)
        m[k] = asfloat(models.Load(((FIT_ROUNDS - 1u) * MODEL_WORDS + k) * 4u));
    const float2 uv = (float2(texel) + 0.5) * scale.xy / float2(full.xy);
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float w = m[8] * ndc.x + m[9] * ndc.y + m[10] * nearness + 1.0;
    if (!(w > 1e-4))
        return false;
    const float2 previous = float2(m[0] * ndc.x + m[1] * ndc.y + m[2] * nearness + m[3],
        m[4] * ndc.x + m[5] * ndc.y + m[6] * nearness + m[7]) / w;
    motion = float2(previous.x - ndc.x, ndc.y - previous.y) * float2(full.xy) * 0.5 / scale.xy;
    expected = nearness / w;
    return abs(motion.x) < float(size.x) && abs(motion.y) < float(size.y);
}

// ---- a tile's motion
struct Model
{
    float2 motion;            // in the middle of the tile
    float2 byX, byY, byDepth; // and what comes to it a texel to the right, one down, and one DepthStep nearer the middle's surface
};
Model Still(float2 motion)
{
    Model model;
    model.motion = motion;
    model.byX = model.byY = model.byDepth = float2(0.0, 0.0);
    return model;
}
// How much further off than a surface `middle` near one is that is `nearness` near. Counted so that a turn by one angle weighs the
// same across the picture and into it; the motion of a solid thing is exactly linear in it.
float DepthStep(float middle, float nearness)
{
    return float(size.x) * clamp(1.0 - nearness / max(middle, 1e-6), -OWN_SURFACE, OWN_SURFACE);
}
float2 MotionAt(Model model, float2 offset, float depthStep)
{
    return model.motion + model.byX * offset.x + model.byY * offset.y + model.byDepth * depthStep;
}
uint2 PackHalves(float4 values)
{
    return uint2(f32tof16(values.x) | (f32tof16(values.y) << 16u), f32tof16(values.z) | (f32tof16(values.w) << 16u));
}
// w: the verdict, and what the composed motion costs.
uint4 PackTurn(Model model, uint verdict, float cost)
{
    return uint4(PackHalves(float4(model.byX, model.byY)), f32tof16(model.byDepth.x) | (f32tof16(model.byDepth.y) << 16u),
        verdict | (f32tof16(cost) << 16u));
}
Model Unpack(float2 motion, uint4 turned)
{
    Model model;
    model.motion = motion;
    model.byX = float2(f16tof32(turned.x), f16tof32(turned.x >> 16u));
    model.byY = float2(f16tof32(turned.y), f16tof32(turned.y >> 16u));
    model.byDepth = float2(f16tof32(turned.z), f16tof32(turned.z >> 16u));
    return model;
}
uint VerdictIn(uint4 turned)
{
    return turned.w & 7u;
}
// How the nearness changes from texel to texel, to the side where it changes less: at a rim that is the thing itself. From the texel's,
// and from those to its left, above, to its right and below.
float2 SlopeOf(float here, float2 before, float2 after)
{
    const float2 behind = here - before, ahead = after - here;
    return clamp(float2(abs(behind.x) < abs(ahead.x) ? behind.x : ahead.x, abs(behind.y) < abs(ahead.y) ? behind.y : ahead.y),
        -SAME_SURFACE * here, SAME_SURFACE * here);
}
float2 SlopeAt(int2 texel)
{
    return SlopeOf(nearNow.Load(int3(texel, 0)),
        float2(nearNow.Load(int3(Inside(texel - int2(1, 0)), 0)), nearNow.Load(int3(Inside(texel - int2(0, 1)), 0))),
        float2(nearNow.Load(int3(Inside(texel + int2(1, 0)), 0)), nearNow.Load(int3(Inside(texel + int2(0, 1)), 0))));
}

// ---- what a motion costs at a tile. The tiles' passes run one group for a tile or a block, and its 32 threads share the work: each has
// two samples of a window of 64 or one of 32, or half the samples for one of the motions that are tried. A processor works on 32
// threads at once whatever they do, and one that tries fifteen motions after the other spends its time waiting: with a tile for each
// thread and eight in a group these passes took three quarters of all (27 Dec 2026).
#define WINDOW_TILE 1u     // 16 x 16, every second
#define WINDOW_WIDE 2u     // 32 x 32, every fourth
#define WINDOW_SEARCH 3u   // WINDOW_TILE, half of it
// What the threads keep for each other lies in the group's shared memory. An array of the thread's own is local memory, which the driver
// sets aside for every thread the card could run at once (623 MB on an RTX 4080), and a pass that needs more of it than the one before
// waits until everything else on the card is through: beside frame generation 0.7 ms became 8.7, in a game 16 to 40 (27 Dec 2026). So
// there is no array here with an index that is not known when this is compiled, except in shared memory. The passes that run for every
// texel keep only what their group sees there, a few kilobytes: a processor has room for few groups with much of it, and with every
// texel's own samples in it they were four times as slow.
#define LANES 32u
static uint lane;                // the thread's number in its group: every program sets it first
static float onSurface;          // how many samples are on the place's own surface
static float counted;            // and count for this motion
// Sums over the group: each thread adds its part (Add), then all of them know the whole (AddUp).
#define MOST_PARTS 17u
groupshared float4 partShared[LANES * MOST_PARTS];
groupshared float4 wholeShared[MOST_PARTS];
void Add(uint part, float4 value)
{
    partShared[part * LANES + lane] = value;
}
void AddUp(uint parts)
{
    GroupMemoryBarrierWithGroupSync();
    [branch] if (lane < parts)
    {
        float4 sum = float4(0.0, 0.0, 0.0, 0.0);
        [unroll] for (uint each = 0u; each < LANES; ++each)
            sum += partShared[lane * LANES + each];
        wholeShared[lane] = sum;
    }
    GroupMemoryBarrierWithGroupSync();
}
int2 Offset(uint window, uint sample)
{
    if (window == WINDOW_SEARCH)
        return int2((sample % 4u) * 2u + ((sample / 4u) & 1u), sample / 4u) * 2 - 7;
    return (int2(sample % 8u, sample / 8u) * 2 - 7) * int(window);
}
float Reach(uint window)   // half the window's width
{
    return window == WINDOW_WIDE ? 14.5 : 7.5;
}
// A sample of this picture. x: its shade, in 8-bit steps; y: 1 on the place's own surface; z: DepthStep from the middle.
float3 SeenAt(int2 centre, float nearness, float2 slope, int2 offset)
{
    const int3 beside = int3(Inside(centre + offset), 0);
    const float there = nearNow.Load(beside), off = there - nearness;
    // As near as the place, or on the plane its slope leads along.
    const float counts = min(abs(off), abs(off - dot(slope, float2(offset))) * (OWN_SURFACE / SAME_SURFACE)) <= OWN_SURFACE * max(nearness, 2e-3) ? 1.0 : 0.0;
    return float3(shadeNow.Load(beside) * 255.0, counts, DepthStep(nearness, there));
}
// The thread's own samples of a window.
struct Seen
{
    float3 at[2];
};
#define OWN_SAMPLES(window) ((window) == WINDOW_SEARCH ? 1u : 2u)
Seen Look(int2 centre, float nearness, float2 slope, uint window)
{
    Seen seen;
    [unroll] for (uint each = 0u; each < 2u; ++each)
        seen.at[each] = each < OWN_SAMPLES(window) ? SeenAt(centre, nearness, slope, Offset(window, lane + each * LANES)) : float3(0.0, 0.0, 0.0);
    return seen;
}
bool InPicture(float2 place)   // in texels, their middles at whole numbers
{
    return all(place >= 0.0) && all(place <= float2(size.xy) - 1.0);
}
float2 PlaceOf(int2 centre, Model model, float2 offset, float depthStep)
{
    return float2(centre) + scale.zw + offset + MotionAt(model, offset, depthStep);
}
float BeforeAt(float2 place)
{
    return shadeBefore.SampleLevel(linearClamp, (place + 0.5) / float2(size.xy), 0.0) * 255.0;
}
// The symmetric 3 x 3 system (`mixed`: xy, xz, yz) by its cofactors.
float3 Solved(float3 squares, float3 mixed, float3 right)
{
    const float3 first = float3(squares.y * squares.z - mixed.z * mixed.z, mixed.y * mixed.z - mixed.x * squares.z,
        mixed.x * mixed.z - squares.y * mixed.y);
    const float3 second = float3(first.y, squares.x * squares.z - mixed.y * mixed.y, mixed.x * mixed.y - squares.x * mixed.z);
    const float3 third = float3(first.z, second.z, squares.x * squares.y - mixed.x * mixed.x);
    const float whole = squares.x * first.x + mixed.x * first.y + mixed.y * first.z;
    return float3(dot(first, right), dot(second, right), dot(third, right)) / max(whole, 1e-12);
}
// What another light explains of what the samples differ by: a share of the last picture's brightness that changes evenly across the place. Its three
// numbers by least squares, from sums over the samples.
#define LIGHT_UNIT 40.0
#define LIGHT_HOLD float3(0.003, 0.01, 0.01)
struct Sums
{
    float4 counts;    // the samples that count; those on the surface; the squares of what they differ by; their brightness
    float4 first;     // the brightness squared, by 1, x, y, xx
    float4 second;    // by xy, yy; the brightness times what they differ by, by 1, x
    float4 third;     // by y
};
Sums None()
{
    Sums sums;
    sums.counts = sums.first = sums.second = sums.third = float4(0.0, 0.0, 0.0, 0.0);
    return sums;
}
// `before`: brightness of the last picture; both it and `differs` 0 where the sample does not count.
void Sum(inout Sums sums, float counts, float surface, float before, float differs, float2 share, float weight)
{
    const float light = before / LIGHT_UNIT, square = weight * light * light, by = weight * light * differs;
    sums.counts += float4(counts, surface, differs * differs, light);
    sums.first += square * float4(1.0, share, share.x * share.x);
    sums.second += float4(square * share.x * share.y, square * share.y * share.y, by, by * share.x);
    sums.third.x += by * share.y;
}
Sums SummedUp(Sums own)
{
    Add(0u, own.counts);
    Add(1u, own.first);
    Add(2u, own.second);
    Add(3u, own.third);
    AddUp(4u);
    own.counts = wholeShared[0];
    own.first = wholeShared[1];
    own.second = wholeShared[2];
    own.third = wholeShared[3];
    return own;
}
float3 LightOf(Sums sums, float scaled)
{
    return Solved(float3(sums.first.xw, sums.second.y) * scaled + LIGHT_HOLD, float3(sums.first.yz, sums.second.x) * scaled,
        float3(sums.second.zw, sums.third.x) * scaled);
}
// What a thread's samples differ by for a motion. x: that; y: the last picture's; z: 1 where it counts; x and y are 0 where it does not.
struct Matched
{
    float3 at[2];
};
float2 ShareOf(uint window, uint each)
{
    return float2(Offset(window, lane + each * LANES)) / Reach(window);
}
// The light of a place, twice: the second time what is far off counts for less. Takes it out of what the samples differ by.
float3 Lit(inout Matched match, Seen seen, uint window)
{
    float3 light = float3(0.0, 0.0, 0.0);
    [unroll] for (uint round = 0u; round < 2u; ++round)
    {
        Sums sums = None();
        [unroll] for (uint each = 0u; each < OWN_SAMPLES(window); ++each)
        {
            const float2 share = ShareOf(window, each);
            float weight = 1.0;
            if (round != 0u)
            {
                const float left = abs(match.at[each].x - dot(match.at[each].y / LIGHT_UNIT * float3(1.0, share), light));
                weight = left < CAP * 2.0 ? 1.0 / (left + 1.0) : 0.0;
            }
            Sum(sums, match.at[each].z, seen.at[each].y, match.at[each].y, match.at[each].x, share, weight);
        }
        sums = SummedUp(sums);
        if (round == 0u)
        {
            counted = max(sums.counts.x, 1.0);
            onSurface = max(sums.counts.y, 1.0);
        }
        light = LightOf(sums, 1.0 / counted);
    }
    [unroll] for (uint last = 0u; last < OWN_SAMPLES(window); ++last)
        match.at[last].x -= dot(match.at[last].y / LIGHT_UNIT * float3(1.0, ShareOf(window, last)), light) * match.at[last].z;
    return light;
}
bool Leaves(int2 centre, float2 motion)
{
    const float2 place = float2(centre) + motion;
    return any(place < 0.0) || any(place > float2(size.xy) - 1.0);
}
// The last frame's nearness at the four texels around where the motion leads.
float4 NearThere(int2 centre, float2 motion)
{
    const float2 first = floor(float2(centre) + motion + scale.zw);
    return nearBefore.GatherRed(linearClamp, (first + 1.0) / float2(size.xy)).wzxy;   // (a gather gives (0,1) (1,1) (1,0) (0,0))
}
// A motion of its own: the surface was about as near a frame ago as it is now.
float DepthCost(int2 centre, float2 motion, float nearness)
{
    const float4 off = abs(NearThere(centre, motion) - nearness);
    const float miss = min(min(off.x, off.y), min(off.z, off.w)) / max(nearness, 2e-3);
    return DEPTH_STEPS * saturate(miss / DEPTH_SHARE - 0.5);
}
float Few(float cost)
{
    return cost * (1.0 + FEW_STEPS / counted) + 2.0 * FEW_STEPS / counted;
}
// With what only the place itself says. The middle of a tile may come from outside the picture when enough of the tile does not.
float Whole(int2 centre, float2 motion, float nearness, float cost)
{
    if (counted < LEAST_INSIDE * onSurface)
        return OUTSIDE_STEPS;
    return cost + (Leaves(centre, motion) ? 1.0 : DepthCost(centre, motion, nearness));
}
// By this a motion is looked for: one look at every sample of WINDOW_SEARCH, the light by least squares, and what is left as a mean square.
void QuickSample(inout Sums sums, int2 centre, Model model, float3 here, uint sample)
{
    const float2 offset = float2(Offset(WINDOW_SEARCH, sample)), place = PlaceOf(centre, model, offset, here.z);
    const float counts = here.y * (InPicture(place) ? 1.0 : 0.0), before = BeforeAt(place) * counts;
    Sum(sums, counts, here.y, before, here.x * counts - before, offset / Reach(WINDOW_SEARCH), 1.0);
}
float QuickFrom(Sums sums, int2 centre, float2 motion, float nearness)
{
    counted = max(sums.counts.x, 1.0);
    onSurface = max(sums.counts.y, 1.0);
    const float3 light = LightOf(sums, 1.0 / counted), right = float3(sums.second.zw, sums.third.x) / counted;
    const float left = 0.8 * sqrt(max(sums.counts.z / counted - dot(light, right), 0.0));
    return Whole(centre, motion, nearness, Few(left) + MEAN_SHARE * min(abs(light.x * sums.counts.w / counted), 2.0 * CAP));
}
// One motion, by the whole group.
float QuickCost(int2 centre, Model model, float nearness, float3 here)
{
    Sums sums = None();
    QuickSample(sums, centre, model, here, lane);
    return QuickFrom(SummedUp(sums), centre, model.motion, nearness);
}
Matched Compared(int2 centre, Model model, Seen seen, uint window, bool everywhere)
{
    Matched match;
    [unroll] for (uint each = 0u; each < 2u; ++each)
    {
        match.at[each] = float3(0.0, 0.0, 0.0);
        if (each < OWN_SAMPLES(window))
        {
            const float2 place = PlaceOf(centre, model, float2(Offset(window, lane + each * LANES)), seen.at[each].z);
            const float before = BeforeAt(place);
            match.at[each] = float3(seen.at[each].x - before, before, 1.0) * (everywhere || InPicture(place) ? seen.at[each].y : 0.0);
        }
    }
    return match;
}
// By this the best is chosen among what was found.
float OwnCost(int2 centre, Model model, float nearness, Seen seen)
{
    Matched match = Compared(centre, model, seen, WINDOW_TILE, false);
    const float3 light = Lit(match, seen, WINDOW_TILE);
    float2 own = float2(0.0, 0.0);
    [unroll] for (uint each = 0u; each < 2u; ++each)
        own += float2(match.at[each].y / LIGHT_UNIT, min(abs(match.at[each].x), CAP)) * match.at[each].z;
    Add(0u, float4(own, 0.0, 0.0));
    AddUp(1u);
    own = wholeShared[0].xy / counted;
    return Whole(centre, model.motion, nearness, Few(own.y) + MEAN_SHARE * min(abs(light.x * own.x), 2.0 * CAP));
}
// And by this a motion is held against the composed one. Samples from outside the picture count as well, with what it has at its rim.
float PlainPictureCost(int2 centre, Model model, Seen seen)
{
    const Matched match = Compared(centre, model, seen, WINDOW_TILE, true);
    Add(0u, float4(match.at[0].z + match.at[1].z, match.at[0].x + match.at[1].x, 0.0, 0.0));
    AddUp(1u);
    counted = max(wholeShared[0].x, 1.0);
    const float mean = wholeShared[0].y / counted;
    Add(0u, float4(match.at[0].z * abs(match.at[0].x - mean) + match.at[1].z * abs(match.at[1].x - mean), 0.0, 0.0, 0.0));
    AddUp(1u);
    return wholeShared[0].x / counted + MEAN_SHARE * abs(mean);
}
// ---- the same for a texel, by the 5 x 5 around it. All of it is written out, so the samples stay in registers.
static float closeSeen[CLOSE_SAMPLES];    // this picture's, in 8-bit steps; below 0 on another surface
static float closeSteps[CLOSE_SAMPLES];   // DepthStep from the middle
int2 CloseOffset(uint sample)
{
    return int2(sample % uint(CLOSE), sample / uint(CLOSE)) - CLOSE / 2;
}
// What the 8 x 8 texels of a group see, two more to each side: read once for all of them, four at a time.
#define CLOSE_ACROSS 12
groupshared float2 closeShared[CLOSE_ACROSS * CLOSE_ACROSS];   // how near, and the shade
static int closeAt;                                            // the thread's own texel in it
void ReadClose(uint2 group, uint2 within, uint index)
{
    closeAt = (int(within.y) + CLOSE / 2) * CLOSE_ACROSS + int(within.x) + CLOSE / 2;
    [branch] if (index < uint(CLOSE_ACROSS * CLOSE_ACROSS / 4))
    {
        const int2 pair = int2(index % uint(CLOSE_ACROSS / 2), index / uint(CLOSE_ACROSS / 2)) * 2;
        const float2 between = (float2(int2(group * 8u) + pair - CLOSE / 2) + 1.0) / float2(size.xy);
        const float4 there = nearNow.GatherRed(linearClamp, between), shade = shadeNow.GatherRed(linearClamp, between);
        const int at = pair.y * CLOSE_ACROSS + pair.x;
        closeShared[at] = float2(there.w, shade.w);
        closeShared[at + 1] = float2(there.z, shade.z);
        closeShared[at + CLOSE_ACROSS] = float2(there.x, shade.x);
        closeShared[at + CLOSE_ACROSS + 1] = float2(there.y, shade.y);
    }
    GroupMemoryBarrierWithGroupSync();
}
float2 CloseSlope()
{
    return SlopeOf(closeShared[closeAt].x, float2(closeShared[closeAt - 1].x, closeShared[closeAt - CLOSE_ACROSS].x),
        float2(closeShared[closeAt + 1].x, closeShared[closeAt + CLOSE_ACROSS].x));
}
void LookClose()
{
    const float nearness = closeShared[closeAt].x, unit = OWN_SURFACE * max(nearness, 2e-3);
    const float2 slope = CloseSlope();
    float there[CLOSE_SAMPLES], shade[CLOSE_SAMPLES];
    [unroll] for (uint read = 0u; read < CLOSE_SAMPLES; ++read)
    {
        const int2 beside = CloseOffset(read);
        const float2 seen = closeShared[closeAt + beside.y * CLOSE_ACROSS + beside.x];
        there[read] = seen.x;
        shade[read] = seen.y;
    }
    onSurface = 0.0;
    [unroll] for (uint one = 0u; one < CLOSE_SAMPLES; ++one)
    {
        const float off = there[one] - nearness;
        const bool counts = min(abs(off), abs(off - dot(slope, float2(CloseOffset(one)))) * (OWN_SURFACE / SAME_SURFACE)) <= unit;
        closeSeen[one] = counts ? shade[one] * 255.0 : -1.0;
        closeSteps[one] = DepthStep(nearness, there[one]);
        onSurface += counts ? 1.0 : 0.0;
    }
    onSurface = max(onSurface, 1.0);
}
// `plain`: as PlainPictureCost, else as OwnCost.
float CloseCost(int2 centre, Model model, float nearness, bool plain)
{
    const float2 from = float2(centre) + scale.zw, whole = float2(size.xy);
    float differs[CLOSE_SAMPLES], counts[CLOSE_SAMPLES];
    [unroll] for (uint read = 0u; read < CLOSE_SAMPLES; ++read)
    {
        const float2 offset = float2(CloseOffset(read)), place = from + offset + MotionAt(model, offset, closeSteps[read]);
        counts[read] = closeSeen[read] >= 0.0 && (plain || InPicture(place)) ? 1.0 : 0.0;
        differs[read] = closeSeen[read] - shadeBefore.SampleLevel(linearClamp, (place + 0.5) / whole, 0.0) * 255.0;
    }
    float sum = 0.0;
    counted = 0.0;
    [unroll] for (uint first = 0u; first < CLOSE_SAMPLES; ++first)
    {
        sum += differs[first] * counts[first];
        counted += counts[first];
    }
    counted = max(counted, 1.0);
    float mean = sum / counted, cost = 0.0;
    if (plain)
    {
        [unroll] for (uint each = 0u; each < CLOSE_SAMPLES; ++each)
            cost += counts[each] * abs(differs[each] - mean);
        return cost / counted + MEAN_SHARE * abs(mean);
    }
    // The mean once more without what is far from it.
    float kept = 0.0, weight = 0.0;
    [unroll] for (uint second = 0u; second < CLOSE_SAMPLES; ++second)
    {
        const float counting = abs(differs[second] - mean) < CAP * 2.0 ? counts[second] : 0.0;
        kept += differs[second] * counting;
        weight += counting;
    }
    mean = kept / max(weight, 1.0);
    [unroll] for (uint last = 0u; last < CLOSE_SAMPLES; ++last)
        cost += counts[last] * min(abs(differs[last] - mean), CLOSE_CAP);
    return Whole(centre, model.motion, nearness, Few(cost / counted) + MEAN_SHARE * min(abs(mean), 2.0 * CLOSE_CAP));
}
// `picture`: PlainPictureCost's or CloseCost's, just before.
float PlainCost(int2 centre, Model model, float nearness, float picture)
{
    return Few(picture) + DepthCost(centre, model.motion, nearness) + (Leaves(centre, model.motion) ? OUTSIDE_STEPS : 0.0);
}
// The composed motion, with the nearness it foresees there, and the share of its cost another has to stay under.
float GivenCost(int2 centre, float2 motion, float expected, float picture, out float share)
{
    const float4 there = NearThere(centre, motion);
    const float nearest = max(max(there.x, there.y), max(there.z, there.w)), furthest = min(min(there.x, there.y), min(there.z, there.w));
    const float unit = max(expected, 2e-3);
    const bool outside = Leaves(centre, motion);
    float cost = picture;
    if (outside || furthest > expected + unit * DEPTH_SHARE * 0.5)
        cost = min(cost, FORESEEN_STEPS);
    else
        cost += DEPTH_STEPS * saturate((expected - nearest) / unit / DEPTH_SHARE - 0.5);
    const bool exact = !outside && expected > 0.0 && furthest <= expected + unit * EXACT_SHARE && nearest >= expected - unit * EXACT_SHARE
        && nearest - furthest < unit * 0.05;
    share = exact ? BETTER_EXACT : BETTER;
    return cost;
}
// What the last frame's depth says of the camera's motion.
uint Verdict(int2 centre, float2 motion, float expected)
{
    if (Leaves(centre, motion))
        return VERDICT_OUTSIDE;
    const float4 there = max(NearThere(centre, motion), LEAST_NEARNESS);
    const float nearest = max(max(there.x, there.y), max(there.z, there.w)), furthest = min(min(there.x, there.y), min(there.z, there.w));
    const float foreseen = max(expected, LEAST_NEARNESS);
    if (nearest < foreseen * (1.0 - EXACT_SHARE))
        return VERDICT_MOVED;
    if (furthest > foreseen * (1.0 + EXACT_SHARE))
        return furthest < foreseen * (1.0 + NEARER_SHARE) ? VERDICT_NEARER : VERDICT_HIDDEN;
    return VERDICT_STANDS;
}
bool Trusted()
{
    const uint2 said = tally.Load2(0u);
    return said.x >= said.y * 2u;
}
// What the depth said, as far as it is to be believed.
uint Believed(uint verdict)
{
    return (verdict == VERDICT_MOVED || verdict == VERDICT_NEARER) && !Trusted() ? VERDICT_NONE : verdict;
}
// The composed motion of a texel, whether it is another than the camera's, and what it costs.
struct Composed
{
    float2 motion, camera, game;   // `game`: the vector it wrote, where `written`
    float nearness, cost, share, least;
    uint verdict;
    bool known, own, left, written;   // `left`: a zero nobody wrote
    bool replaced;                    // the composer took the camera's motion instead of the game's vector
};
Composed ComposedAt(int2 texel, float picture)   // `picture`: what PlainPictureCost or CloseCost gives for the composed motion
{
    Composed composed;
    float expected;
    composed.nearness = nearNow.Load(int3(texel, 0));
    composed.motion = DraftAt(texel);
    composed.known = CameraAt(texel, composed.nearness, composed.camera, expected);
    composed.own = !composed.known || distance(composed.motion, composed.camera) > OWN_REACH;
    composed.written = Wrote(texel, composed.game);
    composed.replaced = composed.written && !composed.own && distance(composed.game, composed.camera) > OWN_REACH;
    composed.left = composed.own && composed.known && !composed.written && all(composed.motion == 0.0);
    composed.cost = GivenCost(texel, composed.motion, composed.own ? composed.nearness : expected, picture, composed.share);
    composed.verdict = composed.left ? VERDICT_LEFT : composed.own ? VERDICT_NONE : Verdict(texel, composed.motion, expected);
    if (composed.own)
        composed.share = composed.left ? LEFT_BETTER : BETTER;
    composed.least = composed.left ? LEFT_STEPS : BETTER_STEPS;
    return composed;
}
// Right as it is: the game wrote it, and the camera says the same.
bool Settled(Composed composed)
{
    return composed.written && !composed.own && !composed.replaced;
}

// ---- the fit: from a model, the one near it that explains the picture best, by the slopes of the last picture under every sample.
// Four numbers each way, and three for the light (Lit). Samples that are far off count for less, those past twice CAP not at all.
#define FIT_SOFT 2.0
#define FIT_HOLD 0.02      // how strongly the model is held where the picture says little
float2x2 Inverse2(float2x2 m)
{
    return float2x2(m[1][1], -m[0][1], -m[1][0], m[0][0]) / max(m[0][0] * m[1][1] - m[0][1] * m[1][0], 1e-20);
}
float3x3 Inverse3(float3x3 m)   // of a symmetric one
{
    const float3 first = cross(m[1], m[2]), second = cross(m[2], m[0]), third = cross(m[0], m[1]);
    return float3x3(first, second, third) / max(dot(m[0], first), 1e-20);
}
float4x4 Inverse4(float4x4 m)   // of a symmetric one, by its quarters
{
    const float2x2 a = float2x2(m[0].xy, m[1].xy), b = float2x2(m[0].zw, m[1].zw), d = float2x2(m[2].zw, m[3].zw);
    const float2x2 aInverse = Inverse2(a), out2 = mul(aInverse, b), rest = Inverse2(d - mul(transpose(b), out2));
    const float2x2 corner = -mul(out2, rest), top = aInverse - mul(corner, transpose(out2));
    return float4x4(top[0], corner[0], top[1], corner[1], corner[0][0], corner[1][0], rest[0], corner[0][1], corner[1][1], rest[1]);
}
// Every product of the four numbers one way by themselves, as sums (`first`: by 1, x, y, depth; `second`: xx, xy, x depth, yy; `third`: y depth, depth twice).
float4x4 Square4(float4 first, float4 second, float2 third)
{
    return float4x4(first, float4(first.y, second.xyz), float4(first.z, second.y, second.w, third.x), float4(first.w, second.z, third));
}
float4x3 Light4(float4 first, float4 second, float third)
{
    return float4x3(first.xyz, float3(first.y, second.xy), float3(first.z, second.y, second.w), float3(first.w, second.z, third));
}
Model Fitted(int2 centre, Model model, Seen seen, uint window)
{
    const float2 whole = float2(size.xy);
    const float reach = Reach(window);
    Matched match;
    float3 slopes[2];   // the last picture's, and what the sample differs by before the light is taken out
    [unroll] for (uint each = 0u; each < 2u; ++each)
    {
        match.at[each] = slopes[each] = float3(0.0, 0.0, 0.0);
        if (each < OWN_SAMPLES(window))
        {
            const float2 place = PlaceOf(centre, model, float2(Offset(window, lane + each * LANES)), seen.at[each].z);
            const float2 corner = clamp(floor(place), 0.0, whole - 2.0), share = place - corner;
            const float4 four = shadeBefore.GatherRed(linearClamp, (corner + 1.0) / whole) * 255.0;   // (0,1) (1,1) (1,0) (0,0)
            const float top = lerp(four.w, four.z, share.x), bottom = lerp(four.x, four.y, share.x);
            const float before = lerp(top, bottom, share.y), differs = seen.at[each].x - before;
            const float counts = InPicture(place) ? seen.at[each].y : 0.0;
            match.at[each] = float3(differs, before, 1.0) * counts;
            slopes[each] = float3(lerp(four.z - four.w, four.y - four.x, share.y), bottom - top, differs) * counts;
        }
    }
    Lit(match, seen, window);
    // The motion's four numbers across and four down, the light's three: the system in blocks, as sums over the samples.
    float4 parts[MOST_PARTS];
    [unroll] for (uint none = 0u; none < MOST_PARTS; ++none)
        parts[none] = float4(0.0, 0.0, 0.0, 0.0);
    [unroll] for (uint one = 0u; one < OWN_SAMPLES(window); ++one)
    {
        const float left = abs(match.at[one].x), weight = left < CAP * 2.0 ? match.at[one].z / (left + FIT_SOFT) : 0.0;
        const float3 slope = slopes[one];
        const float light = match.at[one].y / LIGHT_UNIT;
        const float4 by = float4(1.0, ShareOf(window, one), seen.at[one].z * 2.0 / reach);
        const float4 by2 = float4(by.y * by.yzw, by.z * by.z);
        const float2 by3 = by.w * by.zw;
        const float3 across = weight * slope.x * float3(slope.xy, light), down = weight * slope.y * float3(slope.y, light, slope.z);
        const float lights = weight * light * light;
        parts[0] += across.x * by;
        parts[1] += across.x * by2;
        parts[2] += float4(across.x * by3, across.y * by3);
        parts[3] += across.y * by;
        parts[4] += across.y * by2;
        parts[5] += down.x * by;
        parts[6] += down.x * by2;
        parts[7] += float4(down.x * by3, across.z * by3.x, down.y * by3.x);
        parts[8] += across.z * by;
        parts[9] += across.z * by2;
        parts[10] += down.y * by;
        parts[11] += down.y * by2;
        parts[12] += lights * float4(by.xyz, by2.x);
        parts[13] += float4(lights * by2.yw, weight, 0.0);
        parts[14] += weight * slope.x * slope.z * by;
        parts[15] += down.z * by;
        parts[16] += float4(weight * light * slope.z * by.xyz, 0.0);
    }
    [unroll] for (uint part = 0u; part < MOST_PARTS; ++part)
        Add(part, parts[part]);
    AddUp(MOST_PARTS);
    [unroll] for (uint all1 = 0u; all1 < MOST_PARTS; ++all1)
        parts[all1] = wholeShared[all1];
    const float total = parts[13].z, scaled = 1.0 / max(total, 1e-20);
    float4x4 across2 = Square4(parts[0], parts[1], parts[2].xy) * scaled, both = Square4(parts[3], parts[4], parts[2].zw) * scaled,
        down2 = Square4(parts[5], parts[6], parts[7].xy) * scaled;
    const float4 hold = float4(1.0, 2.0, 2.0, 4.0) * (FIT_HOLD * (parts[0].x + parts[5].x) * scaled) + 0.02;
    [unroll] for (uint held = 0u; held < 4u; ++held)
    {
        across2[held][held] += hold[held];
        down2[held][held] += hold[held];
    }
    const float3x3 light2 = float3x3(parts[12].xyz, float3(parts[12].y, parts[12].w, parts[13].x), float3(parts[12].z, parts[13].xy)) * scaled
        + float3x3(LIGHT_HOLD.x, 0.0, 0.0, 0.0, LIGHT_HOLD.y, 0.0, 0.0, 0.0, LIGHT_HOLD.z);
    const float4x3 acrossLight = Light4(parts[8], parts[9], parts[7].z) * scaled, downLight = Light4(parts[10], parts[11], parts[7].w) * scaled;
    // The light goes out first, then what is across.
    const float3x3 lightInverse = Inverse3(light2);
    const float4x3 acrossOut = mul(acrossLight, lightInverse), downOut = mul(downLight, lightInverse);
    across2 -= mul(acrossOut, transpose(acrossLight));
    both -= mul(acrossOut, transpose(downLight));
    down2 -= mul(downOut, transpose(downLight));
    const float4 rightAcross = (parts[14] - mul(acrossOut, parts[16].xyz)) * scaled, rightDown = (parts[15] - mul(downOut, parts[16].xyz)) * scaled;
    const float4x4 acrossInverse = Inverse4(across2), bothOut = mul(transpose(both), acrossInverse);
    const float4 foundDown = mul(Inverse4(down2 - mul(bothOut, both)), rightDown - mul(bothOut, rightAcross));
    const float4 foundAcross = mul(acrossInverse, rightAcross - mul(both, foundDown));
    // No more than two texels at a time.
    const float2 motion = float2(foundAcross.x, foundDown.x);
    const float brake = 1.0 / max(length(motion) * 0.5, 1.0);
    Model fitted;
    fitted.motion = model.motion + motion * brake;
    fitted.byX = clamp(model.byX + float2(foundAcross.y, foundDown.y) * brake / reach, -MOST_TURN, MOST_TURN);
    fitted.byY = clamp(model.byY + float2(foundAcross.z, foundDown.z) * brake / reach, -MOST_TURN, MOST_TURN);
    fitted.byDepth = clamp(model.byDepth + float2(foundAcross.w, foundDown.w) * brake * 2.0 / reach, -MOST_TURN, MOST_TURN);
    if (!(total > 0.0))
        fitted = model;
    return fitted;
}

// ---- the tiles
uint Hash(uint value)
{
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    return value ^ (value >> 16u);
}
// Two numbers between -1 and 1, the same for the same tile, frame and `which`.
float2 Guess(uint2 tile, uint which)
{
    const uint value = Hash(Hash(tile.x + tile.y * 4096u) ^ (state.w * 64u + which));
    return float2(value & 0xffffu, value >> 16u) / 32767.5 - 1.0;
}
int2 TileMiddle(uint2 tile)
{
    return Inside(int2(tile) * TILE + TILE / 2);
}
// ---- what is to be tried. Each of the first threads puts one motion in its place (Ask), all of them are measured side by side
// (CostAsked), and then every thread goes through them in their order (Best): the same choice as one after the other.
#define MOST_ASKED 16u
groupshared float3 seenShared[LANES];                   // WINDOW_SEARCH's samples
groupshared float4 askedMotion[MOST_ASKED];             // xy: motion, zw: byX
groupshared float4 askedTurn[MOST_ASKED];               // xy: byY, zw: byDepth
groupshared float askedCost[LANES];                     // below 0 where nothing was asked
static Model foundModel;
static float foundCost;
void Ask(Model model, bool there)
{
    [branch] if (lane < MOST_ASKED)
    {
        askedMotion[lane] = float4(model.motion, model.byX);
        askedTurn[lane] = float4(model.byY, model.byDepth);
        askedCost[lane] = there ? 0.0 : -1.0;
    }
}
Model AskedAt(uint index)
{
    const float4 first = askedMotion[index], second = askedTurn[index];
    Model model;
    model.motion = first.xy;
    model.byX = first.zw;
    model.byY = second.xy;
    model.byDepth = second.zw;
    return model;
}
// After Ask, and after seenShared was written: two threads for each motion, with half the samples each.
void CostAsked(int2 centre, float nearness)
{
    GroupMemoryBarrierWithGroupSync();
    const uint which = lane % MOST_ASKED, start = lane / MOST_ASKED * 16u;
    const bool there = askedCost[which] >= 0.0;
    const Model model = AskedAt(which);
    Sums sums = None();
    [branch] if (there)
    {
        [unroll] for (uint each = 0u; each < 16u; ++each)
            QuickSample(sums, centre, model, seenShared[start + each], start + each);
    }
    Add(0u, sums.counts);
    Add(1u, sums.first);
    Add(2u, sums.second);
    Add(3u, sums.third);
    GroupMemoryBarrierWithGroupSync();
    [branch] if (lane < MOST_ASKED && there)
    {
        const uint other = lane + MOST_ASKED;
        sums.counts += partShared[other];
        sums.first += partShared[LANES + other];
        sums.second += partShared[2u * LANES + other];
        sums.third += partShared[3u * LANES + other];
        askedCost[lane] = QuickFrom(sums, centre, model.motion, nearness);
    }
    GroupMemoryBarrierWithGroupSync();
}
// One that says the same again as the best so far is passed over. `enough`: once the best costs no more, those after the first are too.
void Better(Model model, float cost)
{
    if (distance(model.motion, foundModel.motion) >= 0.1 && cost < foundCost - 1e-3)
    {
        foundCost = cost;
        foundModel = model;
    }
}
void Best(uint count, float enough)
{
    [loop] for (uint each = 0u; each < count; ++each)
    {
        const float cost = askedCost[each];
        if (cost >= 0.0 && (each == 0u || foundCost > enough))
            Better(AskedAt(each), cost);
    }
}
// Nothing found yet; the first that is tried stands.
void Begin()
{
    foundModel = Still(float2(1e6, 1e6));
    foundCost = 1e9;
}
static const int2 LAST[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
static const int2 BESIDE[8] = {int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1), int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2)};
static const int2 NINE[9] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1), int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1)};
int2 InsideTiles(int2 tile)
{
    return clamp(tile, int2(0, 0), int2(size.zw) - 1);
}
float4 TileAt(int2 tile)
{
    return tilesIn.Load(int3(InsideTiles(tile), 0));
}
// A model of a tile's, carried on to a place `nearness` near. `middle`: how near the tile's own middle is, or was.
Model Moved(Model model, int2 tile, float middle, int2 place, float nearness)
{
    model.motion = MotionAt(model, float2(place - TileMiddle(uint2(tile))), DepthStep(middle, nearness));
    return model;
}
Model Carried(int2 tile, float middle, int2 place, float nearness)
{
    return Moved(Unpack(tilesIn.Load(int3(tile, 0)).xy, turnsIn.Load(int3(tile, 0))), tile, middle, place, nearness);
}
float TileNearness(int2 tile)
{
    return nearNow.Load(int3(TileMiddle(uint2(tile)), 0));
}
// ---- the blocks
uint2 Blocks()
{
    return (size.zw + uint(BLOCK) - 1u) / uint(BLOCK);
}
int2 TileOf(int2 block, uint which)
{
    return block * BLOCK + int2(which % uint(BLOCK), which / uint(BLOCK));
}
// What a block found, carried on to a place. False: it did not look, or there is none. `middle`: how near the tile is that it is of.
bool KeyAt(int2 block, int2 place, float nearness, out Model model, out float middle, out float cost)
{
    model = Still(float2(0.0, 0.0));
    middle = cost = 0.0;
    bool there = all(block >= 0) && all(block < int2(Blocks()));
    [branch] if (there)
    {
        const float4 key = keysIn.Load(int3(block, 0));
        const int2 tile = TileOf(block, uint(max(key.z, 1.0)) - 1u);
        there = key.z != 0.0;
        middle = TileNearness(InsideTiles(tile));
        cost = key.w;
        model = Moved(Unpack(key.xy, keyTurnsIn.Load(int3(block, 0))), tile, middle, place, nearness);
    }
    return there;
}
void KeyOut(uint2 block, float which)
{
    [branch] if (lane == 0u)
    {
        tilesOut[block] = float4(foundModel.motion, which, foundCost);
        turnsOut[block] = PackTurn(foundModel, 0u, 0.0);
    }
}
void KeyNone(uint2 block)
{
    [branch] if (lane == 0u)
    {
        tilesOut[block] = float4(0.0, 0.0, 0.0, 0.0);
        turnsOut[block] = uint4(0u, 0u, 0u, 0u);
    }
}
// The motions there are reasons for besides those found, two at most: the camera's, the game's vector as it is and with the camera's.
bool Reason(uint which, int2 centre, float2 composed, float nearness, out float2 motion)
{
    float2 camera, game;
    float expected;
    motion = float2(0.0, 0.0);
    bool there = CameraAt(centre, nearness, camera, expected);
    if (there)
    {
        const bool wrote = Wrote(centre, game);
        if (distance(composed, camera) > OWN_REACH)
            motion = which == 0u ? camera : camera + composed;
        else
        {
            motion = which == 0u ? game : camera + game;
            there = wrote && distance(game, camera) > OWN_REACH;
        }
    }
    return there;
}

[numthreads(32, 1, 1)]
void MoverJudgeCS(uint3 id : SV_GroupID, uint index : SV_GroupIndex)
{
    lane = index;
    const int2 centre = TileMiddle(id.xy);
    const float picture = PlainPictureCost(centre, Still(DraftAt(centre)),
        Look(centre, nearNow.Load(int3(centre, 0)), SlopeAt(centre), WINDOW_TILE));
    [branch] if (lane == 0u)
    {
        Composed composed = ComposedAt(centre, picture);
        uint was;
        if (composed.verdict == VERDICT_STANDS && composed.nearness > LEAST_NEARNESS)
            tally.InterlockedAdd(0u, 1u, was);
        if (composed.verdict == VERDICT_MOVED)
        {
            tally.InterlockedAdd(4u, 1u, was);
            composed.cost = max(composed.cost, FORESEEN_STEPS);
        }
        const bool settled = Settled(composed);
        const bool explained = settled || composed.cost <= (composed.left ? LEFT_FLAG : FLAG_STEPS);
        tilesOut[id.xy] = float4(composed.motion, explained ? 0.0 : max(min(composed.cost * composed.share, composed.cost - composed.least), 1e-3),
            composed.cost);
        turnsOut[id.xy] = PackTurn(Still(composed.motion), settled ? VERDICT_STANDS : composed.verdict, composed.cost);
    }
}

[numthreads(32, 1, 1)]
void MoverSeekCS(uint3 id : SV_GroupID, uint index : SV_GroupIndex)
{
    lane = index;
    // The block's tile that the composed motion explains worst.
    float worst = 0.0, which = 0.0;
    int2 home = int2(0, 0);
    float2 composed = float2(0.0, 0.0);
    [unroll] for (uint one = 0u; one < uint(BLOCK * BLOCK); ++one)
    {
        const int2 tile = TileOf(int2(id.xy), one);
        const float4 judged = TileAt(tile);
        if (all(tile < int2(size.zw)) && judged.z > 0.0 && judged.w > worst)
        {
            worst = judged.w;
            which = float(one) + 1.0;
            home = tile;
            composed = judged.xy;
        }
    }
    [branch] if (which == 0.0)
        KeyNone(id.xy);
    else
    {
        const int2 centre = TileMiddle(uint2(home));
        const float nearness = nearNow.Load(int3(centre, 0));
        const Seen seen = Look(centre, nearness, SlopeAt(centre), WINDOW_SEARCH);
        seenShared[lane] = seen.at[0];
        // The composed motion, nothing, the reasons, and what was found there a frame ago.
        Model model = Still(lane == 0u ? composed : float2(0.0, 0.0));
        bool there = lane < 2u;
        [branch] if (lane == 2u || lane == 3u)
            there = Reason(lane - 2u, centre, composed, nearness, model.motion);
        [branch] if (state.z != 0u && lane >= 4u && lane < 9u)
        {
            const int2 tile = InsideTiles(home + LAST[lane - 4u]);
            model = Moved(Unpack(keysIn.Load(int3(tile, 0)).xy, keyTurnsIn.Load(int3(tile, 0))), tile,
                nearBefore.Load(int3(TileMiddle(uint2(tile)), 0)), centre, nearness);
            there = true;
        }
        Ask(model, there);
        CostAsked(centre, nearness);
        Begin();
        Best(9u, -1.0);
        // A fit from the best of those, then the guesses.
        model = Fitted(centre, foundModel, seen, WINDOW_SEARCH);
        if (lane != 0u)
            model = Still(composed + Guess(id.xy, lane - 1u) * REACH_SHARE * float(size.x));
        Ask(model, lane <= GUESSES);
        CostAsked(centre, nearness);
        Best(GUESSES + 1u, ENOUGH_STEPS);
        KeyOut(id.xy, which);
    }
}

[numthreads(32, 1, 1)]
void MoverSpreadCS(uint3 id : SV_GroupID, uint index : SV_GroupIndex)
{
    lane = index;
    const float4 key = keysIn.Load(int3(id.xy, 0));
    [branch] if (key.z == 0.0)
        KeyNone(id.xy);
    else
    {
        const int2 centre = TileMiddle(uint2(TileOf(int2(id.xy), uint(key.z) - 1u)));
        const float nearness = nearNow.Load(int3(centre, 0));
        const Seen seen = Look(centre, nearness, SlopeAt(centre), WINDOW_SEARCH);
        seenShared[lane] = seen.at[0];
        Model model = Still(float2(0.0, 0.0));
        float middle, cost;
        bool there = false;
        [branch] if (lane < 8u)
            there = KeyAt(int2(id.xy) + BESIDE[lane], centre, nearness, model, middle, cost);
        Ask(model, there);
        CostAsked(centre, nearness);
        foundModel = Unpack(key.xy, keyTurnsIn.Load(int3(id.xy, 0)));
        foundCost = key.w;
        Best(8u, -1.0);
        // The first time a change and a fit, the second time two fits.
        [loop] for (uint next = 0u; next < 2u; ++next)
        {
            model = foundModel;
            model.motion += Guess(id.xy, GUESSES) * 6.0;
            [branch] if (turn != 0u || next != 0u)
                model = Fitted(centre, foundModel, seen, WINDOW_SEARCH);
            Better(model, QuickCost(centre, model, nearness, seen.at[0]));
        }
        KeyOut(id.xy, key.z);
    }
}

[numthreads(32, 1, 1)]
void MoverSettleCS(uint3 id : SV_GroupID, uint index : SV_GroupIndex)
{
    lane = index;
    const float4 key = keysIn.Load(int3(id.xy, 0));
    [branch] if (key.z == 0.0)
        KeyNone(id.xy);
    else
    {
        const int2 centre = TileMiddle(uint2(TileOf(int2(id.xy), uint(key.z) - 1u)));
        const float nearness = nearNow.Load(int3(centre, 0)), unit = OWN_SURFACE * max(nearness, 2e-3);
        const float2 slope = SlopeAt(centre);
        const Seen seen = Look(centre, nearness, slope, WINDOW_TILE), wide = Look(centre, nearness, slope, WINDOW_WIDE);
        foundModel = Unpack(key.xy, keyTurnsIn.Load(int3(id.xy, 0)));
        foundCost = 0.0;
        // The blocks of its surface that say about the same, each by how little it costs.
        Model mean = Still(float2(0.0, 0.0));
        float weights = 0.0;
        [branch] if (lane < 9u)
        {
            Model beside;
            float middle, costs;
            const bool there = KeyAt(int2(id.xy) + NINE[lane], centre, nearness, beside, middle, costs);
            if (there && abs(middle - nearness) <= unit)
            {
                weights = saturate(1.0 - distance(beside.motion, foundModel.motion) * 0.5) / (1.0 + costs);
                mean = beside;
            }
        }
        Add(0u, float4(mean.motion, mean.byX) * weights);
        Add(1u, float4(mean.byY, mean.byDepth) * weights);
        Add(2u, float4(weights, 0.0, 0.0, 0.0));
        AddUp(3u);
        weights = wholeShared[2].x;
        const float4 first = wholeShared[0] / max(weights, 1e-20), second = wholeShared[1] / max(weights, 1e-20);
        mean.motion = first.xy;
        mean.byX = first.zw;
        mean.byY = second.xy;
        mean.byDepth = second.zw;
        // What it has (so far its cost was the search's), what they agree on, and two fits.
        [loop] for (uint next = 0u; next < 4u; ++next)
        {
            Model model = foundModel;
            [branch] if (next >= 2u)
                model = Fitted(centre, foundModel, wide, WINDOW_WIDE);
            if (next == 1u)
                model = mean;
            const float cost = OwnCost(centre, model, nearness, seen);
            if (next == 0u || ((next >= 2u || weights > 0.0) && cost < foundCost * SETTLE_BETTER + 0.05))
            {
                foundCost = cost;
                foundModel = model;
            }
        }
        KeyOut(id.xy, key.z);
    }
}

[numthreads(32, 1, 1)]
void MoverTakeCS(uint3 id : SV_GroupID, uint index : SV_GroupIndex)
{
    lane = index;
    const float4 tile = TileAt(int2(id.xy));
    const uint4 turned = turnsIn.Load(int3(id.xy, 0));
    [branch] if (tile.z <= 0.0)
    {
        [branch] if (lane == 0u)
        {
            const uint verdict = Believed(VerdictIn(turned));
            tilesOut[id.xy] = float4(tile.xy, verdict <= VERDICT_STANDS ? STANDS : UNKNOWN, tile.w);
            turnsOut[id.xy] = uint4(turned.xyz, (turned.w & ~7u) | verdict);
        }
    }
    else
    {
        const int2 centre = TileMiddle(id.xy);
        const float nearness = nearNow.Load(int3(centre, 0));
        const float2 slope = SlopeAt(centre);
        const Seen seen = Look(centre, nearness, slope, WINDOW_TILE), wide = Look(centre, nearness, slope, WINDOW_WIDE);
        // Every second of the tile's samples, as on a chessboard, is one of the search's: a thread has two of them or none.
        const uint across = lane % 8u, down = lane / 8u;
        [branch] if (((across ^ down) & 1u) == 0u)
        {
            seenShared[down * 4u + across / 2u] = seen.at[0];
            seenShared[down * 4u + across / 2u + 16u] = seen.at[1];
        }
        // The composed motion, what the blocks around it found, and the reasons.
        Model model = Still(lane == 0u ? tile.xy : float2(0.0, 0.0));
        float middle, cost;
        bool there = lane == 0u;
        [branch] if (lane >= 1u && lane < 10u)
            there = KeyAt(int2(id.xy / uint(BLOCK)) + NINE[lane - 1u], centre, nearness, model, middle, cost);
        [branch] if (lane == 10u || lane == 11u)
            there = Reason(lane - 10u, centre, tile.xy, nearness, model.motion);
        Ask(model, there);
        CostAsked(centre, nearness);
        Begin();
        Best(12u, -1.0);
        const Model fitted = Fitted(centre, foundModel, wide, WINDOW_WIDE);
        if (QuickCost(centre, fitted, nearness, seenShared[lane]) < foundCost * SETTLE_BETTER + 0.02)
            foundModel = fitted;
        const float picture = PlainPictureCost(centre, foundModel, seen);
        [branch] if (lane == 0u)
        {
            const uint verdict = Believed(VerdictIn(turned));
            foundCost = PlainCost(centre, foundModel, nearness, picture);
            float limit = tile.z;
            const float composed = f16tof32(turned.w >> 16u);
            if (verdict == VERDICT_MOVED)
                limit = max(limit, min(MOVED_BETTER * composed, MOVED_STEPS));
            // Where the camera leads out of the picture or behind something, most of what fits does so by chance.
            if (verdict == VERDICT_HIDDEN)
                limit = min(limit, HIDDEN_BETTER * min(composed, FORESEEN_STEPS));
            const bool moves = foundCost <= limit && verdict != VERDICT_OUTSIDE;
            const bool maybe = !moves && verdict != VERDICT_OUTSIDE && verdict != VERDICT_HIDDEN
                && foundCost < composed * (verdict == VERDICT_STANDS ? MAYBE_STANDING : MAYBE_BETTER)
                && composed - foundCost >= (verdict == VERDICT_LEFT ? MAYBE_LEFT_STEPS : MAYBE_STEPS);
            tilesOut[id.xy] = float4(foundModel.motion, moves ? MOVES : maybe ? MAYBE : verdict == VERDICT_STANDS ? STANDS : UNKNOWN, foundCost);
            turnsOut[id.xy] = PackTurn(foundModel, verdict, composed);
        }
    }
}

// The models beside a tile, each with 1 where it counts.
#define KEPT 576u
static uint mine;   // the tile's number in its group
groupshared float4 keptMotion[KEPT];
groupshared float4 keptTurn[KEPT];
groupshared float keptCounts[KEPT];
void Keep(uint slot, Model model, float counts)
{
    keptMotion[slot] = float4(model.motion, model.byX);
    keptTurn[slot] = float4(model.byY, model.byDepth);
    keptCounts[slot] = counts;
}
Model Kept(uint slot)
{
    const float4 first = keptMotion[slot], second = keptTurn[slot];
    Model model;
    model.motion = first.xy;
    model.byX = first.zw;
    model.byY = second.xy;
    model.byDepth = second.zw;
    return model;
}
#define LAST_FILL 2u
[numthreads(8, 8, 1)]
void MoverFillCS(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    mine = index;
    if (id.x >= size.z || id.y >= size.w)
        return;
    const int2 home = int2(id.xy);
    float4 tile = TileAt(home);
    uint4 turned = turnsIn.Load(int3(home, 0));
    if (turn == 0u)
    {
        if (tile.z == MOVES || tile.z == MAYBE)
        {
            const int2 middle = TileMiddle(id.xy);
            const float here = nearNow.Load(int3(middle, 0));
            float surface = 0.0, agree = 0.0, clear = 0.0;
            [loop] for (uint around = 0u; around < 9u; ++around)
            {
                const int2 other = home + int2(around % 3u, around / 3u) - 1;
                if (around == 4u || any(other < 0) || any(other >= int2(size.zw)))
                    continue;
                const float there = TileNearness(other);
                if (abs(there - here) > OWN_SURFACE * max(here, 2e-3))
                    continue;
                surface += 1.0;
                const float said = TileAt(other).z;
                if ((said == MOVES || said == MAYBE) && distance(Carried(other, there, middle, here).motion, tile.xy) < AGREES)
                {
                    agree += 1.0;
                    clear += said == MOVES ? 1.0 : 0.0;
                }
            }
            const float asked = tile.w <= SURE_STEPS ? 1.0 : min(3.0, max(1.0, surface * 0.5));
            if (tile.z == MAYBE)
                tile.z = clear >= 1.0 && agree >= asked ? MOVES : VerdictIn(turned) == VERDICT_STANDS ? STANDS : UNKNOWN;
            else if (agree < asked)
                tile.z = UNKNOWN;
        }
    }
    else if (tile.z == UNKNOWN)
    {
        const int2 centre = TileMiddle(id.xy);
        const float nearness = nearNow.Load(int3(centre, 0)), unit = SAME_PLANE * max(nearness, 2e-3);
        const float2 slope = SlopeAt(centre);
        float moving = 0.0, standing = 0.0;
        float2 mean = float2(0.0, 0.0);
        [loop] for (uint beside = 0u; beside < 9u; ++beside)
        {
            Keep(mine * 9u + beside, Still(float2(0.0, 0.0)), 0.0);
            const int2 other = home + int2(beside % 3u, beside / 3u) - 1;
            if (any(other < 0) || any(other >= int2(size.zw)))
                continue;
            const float4 there = TileAt(other);
            const int2 middle = TileMiddle(uint2(other));
            const float2 away = float2(middle - centre);
            const float near = nearNow.Load(int3(middle, 0)), off = near - nearness;
            if (there.z == UNKNOWN || max(abs(off - dot(slope, away)), abs(off - dot(SlopeAt(middle), away))) > unit)
                continue;
            if (there.z == STANDS)
            {
                standing += 1.0;
                continue;
            }
            const Model model = Carried(other, near, centre, nearness);
            Keep(mine * 9u + beside, model, 1.0);
            moving += 1.0;
            mean += model.motion;
        }
        if (VerdictIn(turned) == VERDICT_MOVED)
            standing = 0.0;
        if (moving > standing)
        {
            mean /= moving;
            Model sum = Still(float2(0.0, 0.0));
            float weights = 0.0;
            [loop] for (uint each = 0u; each < 9u; ++each)
            {
                const Model model = Kept(mine * 9u + each);
                const float weight = keptCounts[mine * 9u + each] * (saturate(1.0 - distance(model.motion, mean) / 6.0) + 1e-4);
                sum.motion += model.motion * weight;
                sum.byX += model.byX * weight;
                sum.byY += model.byY * weight;
                sum.byDepth += model.byDepth * weight;
                weights += weight;
            }
            sum.byX /= weights;
            sum.byY /= weights;
            sum.byDepth /= weights;
            tile.xy = sum.motion / weights;
            tile.z = MOVES;
            turned = PackTurn(sum, VerdictIn(turned), f16tof32(turned.w >> 16u));
        }
        else if (standing > 0.0)
            tile.z = STANDS;
    }
    if (turn == LAST_FILL)
    {
        bool near = tile.z == MOVES;
        [loop] for (uint reach = 0u; reach < 9u && !near; ++reach)
            near = TileAt(home + int2(reach % 3u, reach / 3u) - 1).z == MOVES;
        tile.w = near ? 1.0 : 0.0;
    }
    tilesOut[id.xy] = tile;
    turnsOut[id.xy] = turned;
}

// ---- the texels
// The composer leaves a place at zero where the picture stayed put on the screen while the camera moved: the game's interface, what
// the camera carries. The ground that comes out from behind a thing looks like it too, and the rim of a shadow that goes with the
// camera. True where that zero was wrong: it does not explain the picture, and the depth says a still surface was hidden there or
// outside, or that it stood where the camera foresees it and the camera's motion explains the picture as well. After LookClose.
bool Unfounded(int2 texel, float2 camera, float expected)
{
    if (!(length(camera) > GIVEN_REACH))
        return false;
    const float zero = CloseCost(texel, Still(float2(0.0, 0.0)), 0.0, true);
    if (zero <= GIVEN_STEPS)
        return false;
    const uint verdict = Verdict(texel, camera, expected);
    return verdict == VERDICT_HIDDEN || verdict == VERDICT_OUTSIDE
        || (verdict == VERDICT_STANDS && CloseCost(texel, Still(camera), 0.0, true) < zero);
}

[numthreads(8, 8, 1)]
void MoverPickCS(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 within : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    ReadClose(group.xy, within.xy, index);
    if (id.x >= size.x || id.y >= size.y)
        return;
    const int2 texel = int2(id.xy);
    foundModel = Still(DraftAt(texel));
    turnsOut[id.xy] = uint4(0u, 0u, 0u, 0u);
    if (TileAt(int2(id.xy / uint(TILE))).w == 0.0)
    {
        float4 choice = float4(foundModel.motion, 0.0, -1.0);
        float2 camera, game;
        float expected;
        [branch] if (all(foundModel.motion == 0.0) && CameraAt(texel, closeShared[closeAt].x, camera, expected) && !Wrote(texel, game))
        {
            LookClose();
            if (Unfounded(texel, camera, expected))
                choice = float4(camera, GIVEN_BACK, -1.0);
        }
        choiceOut[id.xy] = choice;
        return;
    }
    LookClose();
    const Composed composed = ComposedAt(texel, CloseCost(texel, foundModel, 0.0, true));
    if (Settled(composed))
    {
        choiceOut[id.xy] = float4(composed.motion, 0.0, -1.0);
        return;
    }
    const uint verdict = Believed(composed.verdict);
    foundCost = 1e9;
    const bool written = composed.written && composed.own;
    // The sixteen tiles around it: those of its surface that move.
    const int2 corner = int2(floor((float2(texel) - float(TILE / 2)) / float(TILE)));
    const bool blind = verdict == VERDICT_HIDDEN || verdict == VERDICT_OUTSIDE;
    const float2 slope = CloseSlope();
    const float unit = max(composed.nearness, 2e-3);
    uint moving = 0u, standing = 0u;
    // The nearest four first: most of the others then say nothing new.
    static const int2 NEAREST[16] = {int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1), int2(-1, 0), int2(-1, 1), int2(2, 0), int2(2, 1),
        int2(0, -1), int2(1, -1), int2(0, 2), int2(1, 2), int2(-1, -1), int2(2, -1), int2(-1, 2), int2(2, 2)};
    // What the sixteen are, all read at once and put in that order (a gather gives (0,1) (1,1) (1,0) (0,0)). Only those that have a say
    // are looked at.
    const float2 between = float2(corner) + 1.0, whole = float2(size.zw);
    const float4 above = tilesIn.GatherBlue(linearClamp, (between - 1.0) / whole), aboveRight = tilesIn.GatherBlue(linearClamp, (between + float2(1.0, -1.0)) / whole),
        below = tilesIn.GatherBlue(linearClamp, (between + float2(-1.0, 1.0)) / whole), belowRight = tilesIn.GatherBlue(linearClamp, (between + 1.0) / whole);
    const float4 states[4] = {float4(above.y, aboveRight.x, below.z, belowRight.w), float4(above.x, below.w, aboveRight.y, belowRight.z),
        float4(above.z, aboveRight.w, below.y, belowRight.x), float4(above.w, aboveRight.z, below.x, belowRight.y)};
    uint moves = 0u, known = 0u;
    [unroll] for (uint four = 0u; four < 4u; ++four)
    {
        const uint4 bits = uint4(1u, 2u, 4u, 8u) << (four * 4u);
        const uint4 moved = states[four] == MOVES ? bits : 0u, says = states[four] != UNKNOWN ? bits : 0u;
        moves |= moved.x | moved.y | moved.z | moved.w;
        known |= says.x | says.y | says.z | says.w;
    }
    const uint among = countbits(moves & 15u);
    // Then the camera's motion, and that with the composed one's.
    uint left = (blind ? known : 0u) | (written ? 0u : moves) | (composed.own && composed.known ? 3u << 16u : 0u);
    // What another motion has to do to be taken: cost at most this share, and so much less.
    float share = composed.share, least = composed.least;
    if (among >= 3u && !written && share > BETTER_EXACT)
    {
        share = composed.left ? AMONG_LEFT_BETTER : max(share, AMONG_BETTER);
        least = composed.left ? AMONG_LEFT_STEPS : AMONG_STEPS;
    }
    // Where the composed one costs less than that none can, and unless the depth has its say none is asked: most of what stands still
    // beside a thing that moves.
    const bool open = composed.cost >= least || (!written && (verdict == VERDICT_MOVED || blind));
    if (!open)
        left = 0u;
    // Each texel first goes on to its next motion that has to be measured, then all of them measure at once: 32 share a processor's
    // steps, and with the measuring inside the search every one of them waited for what any other had to measure.
    bool more = true;
    [loop] while (more)
    {
        Model model = Still(float2(0.0, 0.0));
        more = false;
        [loop] while (left != 0u && !more)
        {
            const uint one = firstbitlow(left);
            left &= left - 1u;
            model = Still(composed.camera + (one == 17u ? composed.motion : float2(0.0, 0.0)));
            more = true;
            [branch] if (one < 16u)
            {
                const int2 tile = InsideTiles(corner + NEAREST[one]);
                const float2 motion = tilesIn.Load(int3(tile, 0)).xy;
                const uint4 turned = turnsIn.Load(int3(tile, 0));
                const float middle = TileNearness(tile);
                const bool goes = (moves >> one & 1u) != 0u;
                [branch] if (blind)
                {
                    const int2 there = TileMiddle(uint2(tile));
                    const float2 away = float2(there - texel);
                    const float off = middle - composed.nearness;
                    if (max(abs(off - dot(slope, away)), abs(off - dot(SlopeAt(there), away))) <= TEXEL_PLANE * unit)
                    {
                        moving += goes ? 1u : 0u;
                        standing += goes ? 0u : 1u;
                    }
                }
                more = !written && goes && abs(middle - composed.nearness) <= OWN_SURFACE * unit;
                model = Moved(Unpack(motion, turned), tile, middle, texel, composed.nearness);
            }
            // One that says the same again is not asked again.
            more = more && !(foundCost < 1e8 && distance(model.motion, foundModel.motion) < 0.1);
        }
        [branch] if (more)
        {
            const float cost = CloseCost(texel, model, composed.nearness, false);
            if (cost < foundCost)
            {
                foundCost = cost;
                foundModel = model;
            }
        }
    }
    bool exact = false;   // the game's own vector, with the camera's part or without: as good as one found, it is the better one
    [branch] if (composed.replaced && open)
    {
        [loop] for (uint way = 0u; way < 2u; ++way)
        {
            const Model game = Still(composed.game + (way == 0u ? composed.camera : float2(0.0, 0.0)));
            const float cost = CloseCost(texel, game, composed.nearness, false);
            if (cost < foundCost * 1.15 + 0.3 && (!exact || cost < foundCost))
            {
                foundModel = game;
                foundCost = cost;
                exact = true;
            }
        }
    }
    bool better = false;
    [branch] if (foundCost < 1e8)
    {
        const float cost = PlainCost(texel, foundModel, composed.nearness, CloseCost(texel, foundModel, 0.0, true));
        better = (cost < share * composed.cost && composed.cost - cost >= least)
            || (!written && (verdict == VERDICT_MOVED || (blind && moving > standing)));
    }
    float kind = better ? 1.0 : 0.0;
    if (!better)
    {
        foundModel = Still(composed.motion);
        [branch] if (composed.left)
        {
            float2 camera;
            float expected;
            if (CameraAt(texel, composed.nearness, camera, expected) && Unfounded(texel, camera, expected))
            {
                foundModel = Still(camera);
                kind = GIVEN_BACK;
            }
        }
    }
    choiceOut[id.xy] = float4(foundModel.motion, kind, written || (better && exact) ? -1.0 : float(verdict));
    turnsOut[id.xy] = PackTurn(foundModel, 0u, 0.0);
}

#define TIDY 25u
int2 TidyBeside(int2 texel, uint index, int apart)
{
    return Inside(texel + (int2(index % 5u, index / 5u) - 2) * apart);
}
[numthreads(8, 8, 1)]
void MoverTidyCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y)
        return;
    const int2 texel = int2(id.xy);
    const float4 own = choiceIn.Load(int3(texel, 0));
    const uint4 ownTurn = turnsIn.Load(int3(texel, 0));
    choiceOut[id.xy] = own;
    turnsOut[id.xy] = ownTurn;
    if (own.w < 0.0 && own.z != 1.0)
        return;
    const float nearness = nearNow.Load(int3(texel, 0)), unit = SAME_SURFACE * max(nearness, 2e-3);
    const float2 slope = SlopeAt(texel);
    const int apart = turn == 0u ? 4 : 2;
    float2 motions[TIDY];
    float weights[TIDY], nears[TIDY];   // 1 where one of its surface moves, then how much it counts
    float same = 0.0, moving = 0.0;
    [unroll] for (uint read = 0u; read < TIDY; ++read)
    {
        const int2 beside = TidyBeside(texel, read, apart);
        nears[read] = nearNow.Load(int3(beside, 0));
        const float3 choice = choiceIn.Load(int3(beside, 0)).xyz;
        const bool surface = abs(nears[read] - nearness - dot(slope, float2(beside - texel))) <= unit;
        motions[read] = choice.xy;
        weights[read] = surface && choice.z == 1.0 ? 1.0 : 0.0;
        same += surface ? 1.0 : 0.0;
        moving += weights[read];
    }
    const bool moved = own.w == float(VERDICT_MOVED);
    if (own.w >= 0.0 && moving >= (moved ? 1.0 : max(3.0, 0.5 * same)))
    {
        // Their models, carried on to here.
        float2 said = float2(0.0, 0.0);
        [unroll] for (uint carry = 0u; carry < TIDY; ++carry)
        {
            const int2 beside = TidyBeside(texel, carry, apart);
            motions[carry] = MotionAt(Unpack(motions[carry], turnsIn.Load(int3(beside, 0))), float2(texel - beside), DepthStep(nears[carry], nearness));
            said += motions[carry] * weights[carry];
        }
        said /= moving;
        // What most of them say: those far from the mean count for less, three times.
        float counts[TIDY];
        [unroll] for (uint start = 0u; start < TIDY; ++start)
            counts[start] = weights[start];
        [unroll] for (int round = 0; round < 3; ++round)
        {
            const float reach = round == 0 ? 6.0 : round == 1 ? 3.0 : 1.5;
            float nearer[TIDY];
            float2 sum = float2(0.0, 0.0);
            float whole = 0.0;
            [unroll] for (uint second = 0u; second < TIDY; ++second)
            {
                nearer[second] = weights[second] * saturate(1.0 - distance(motions[second], said) / reach);
                sum += motions[second] * nearer[second];
                whole += nearer[second];
            }
            if (whole > 0.0)
                said = sum / whole;
            [unroll] for (uint keep = 0u; keep < TIDY; ++keep)
                counts[keep] = whole > 0.0 ? nearer[keep] : counts[keep];
        }
        Model sum = Still(float2(0.0, 0.0));
        float total = 0.0;
        [unroll] for (uint last = 0u; last < TIDY; ++last)
        {
            const Model other = Unpack(float2(0.0, 0.0), turnsIn.Load(int3(TidyBeside(texel, last, apart), 0)));
            sum.byX += other.byX * counts[last];
            sum.byY += other.byY * counts[last];
            sum.byDepth += other.byDepth * counts[last];
            total += counts[last];
        }
        total = max(total, 1e-6);
        sum.motion = said;
        sum.byX /= total;
        sum.byY /= total;
        sum.byDepth /= total;
        choiceOut[id.xy] = float4(said, 1.0, own.w);
        turnsOut[id.xy] = PackTurn(sum, 0u, 0.0);
    }
    else if (own.z == 1.0 && moving < 0.25 * same && !moved)
        choiceOut[id.xy] = float4(DraftAt(texel), 0.0, own.w);
}

// Where an output pixel lies among the texels, their middles at whole numbers.
float2 PlaceAt(int2 pixel)
{
    return (float2(pixel) + 0.5) / scale.xy - 0.5;
}
// The first output pixel that has a texel, or one after it, to its upper left: by the same sum as the pixels' own places, so that every
// pixel belongs to one texel whatever the rounding.
int2 FirstPixel(int2 corner)
{
    int2 first = int2(ceil((float2(corner) + 0.5) * scale.xy - 0.5)) - 1;
    first += int2(floor(PlaceAt(first))) < corner ? int2(1, 1) : int2(0, 0);
    first += int2(floor(PlaceAt(first))) < corner ? int2(1, 1) : int2(0, 0);
    return clamp(first, int2(0, 0), int2(full.xy));
}

// A thread for the output pixels between four texels (at 4K 36 of them), from before the first column and row to after the last: they all
// have the same four to go by, and nearly everywhere none of those moves. With a thread for each pixel, that alone was most of this
// pass's time.
[numthreads(8, 8, 1)]
void MoverApplyCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x > size.x + 1u || id.y > size.y + 1u)
        return;
    const int2 corner = int2(id.xy) - 1;
    if (all(choiceIn.GatherBlue(linearClamp, (float2(corner) + 1.0) / float2(size.xy)) == 0.0))
        return;
    const int2 first = FirstPixel(corner), end = FirstPixel(corner + 1);
    if (first.x >= end.x || first.y >= end.y)
        return;
    int2 texels[4];
    float nears[4];
    bool moves[4];
    Model found[4];
    {
        [unroll] for (int one = 0; one < 4; ++one)
        {
            texels[one] = Inside(corner + int2(one & 1, one >> 1));
            nears[one] = nearNow.Load(int3(texels[one], 0));
            const float4 choice = choiceIn.Load(int3(texels[one], 0));
            moves[one] = choice.z != 0.0;
            found[one] = Unpack(choice.xy, turnsIn.Load(int3(texels[one], 0)));
        }
    }
    int2 pixel = first;
    [loop] while (pixel.y < end.y)
    {
        const float2 place = PlaceAt(pixel), share = place - float2(corner);
        const float nearness = NearnessOf(depth.Load(int3(pixel, 0))), unit = SAME_SURFACE * max(nearness, 2e-3);
        float2 sum = float2(0.0, 0.0);
        float moving = 0.0, same = 0.0;
        [unroll] for (int four = 0; four < 4; ++four)
        {
            const float weight = ((four & 1) != 0 ? share.x : 1.0 - share.x) * ((four >> 1) != 0 ? share.y : 1.0 - share.y) + 1e-3;
            if (abs(nears[four] - nearness) > unit)
                continue;
            same += weight;
            if (moves[four])
            {
                moving += weight;
                sum += MotionAt(found[four], place - float2(texels[four]), DepthStep(nears[four], nearness)) * weight;
            }
        }
        const float2 motion = sum / moving * scale.xy;
        if (moving > 0.5 * same && abs(motion.x) < float(full.x) && abs(motion.y) < float(full.y))
        {
            motionOut[pixel] = motion;
            if (also.x != 0u)
                motionScreenOut[int2(pixel.x, int(full.y) - 1 - pixel.y)] = float2(motion.x, -motion.y);
        }
        ++pixel.x;
        if (pixel.x >= end.x)
            pixel = int2(first.x, pixel.y + 1);
    }
}
