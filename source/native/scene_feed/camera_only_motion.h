#pragma once
// SceneFeed Step 0, the camera-only motion proof switch: how do DLSS-G and XeMFG look when the motion vectors hold
// camera motion only and nothing for moving objects? (build\v1.8.0-scenefeed-20261109\DESIGN-scenefeed.md, fact 2.)
//
// The game's motion-vector tag is replaced at our slSetTag / slSetTagForFrame hooks, before either consumer sees it,
// with camera-only vectors computed from the game's depth and sl::Constants::clipToPrevClip. Real DLSS-G and XeMFG
// standalone then read the same rewritten tag. Off unless RTXMFG_SCENEFEED_CAMERA_ONLY=1 or
// [SceneFeed] CameraOnlyMotion=1 in RTX40MFG-UI.ini (read once).
//
// Modelled on xess/motion_fill: per frame, at the tag hooks only barriers and copies are recorded on the game's own
// command list (never pipeline or descriptor state); the compute pass runs on our own list on the presentation queue
// just before the game's Present. Cyberpunk 2077 tags motion before depth in separate legacy slSetTag calls, so a
// frame is assembled across those calls and the replaced tag is committed at the motion tag; a frame whose depth then
// never arrives gets the game's own vectors copied into our texture instead (camera_only_motion.cpp).
//
// Until the per-axis sign is calibrated (camera_only_policy.h) the game's own tag is forwarded and only a 64x36 grid
// is read back. Everything fails closed: any failure forwards the game's tag unchanged.
#include <Windows.h>
#include <d3d12.h>
#include <sl.h>
#include "scene_feed/camera_only_present.h"
#include <cstdint>
#include <vector>

namespace scene_feed::camera_only
{
// Lives on the hook's stack for the forwarded call: a copy of the game's tag array with the motion tag rewritten.
struct TagStorage
{
    std::vector<sl::ResourceTag> tags;
    sl::Resource motion{sl::ResourceType::eTex2d, nullptr};
};

bool Enabled() noexcept;                         // read once; ini or env above

// slSetConstants, after Streamline accepted them (the token read through ReadFrameToken).
void OnConstants(const sl::Constants& values, uint32_t token, uint32_t viewport) noexcept;
// The tag array to forward: `tags` itself when the frame stays the game's (always when the switch is off, with no
// allocation), otherwise `storage.tags.data()`. `framed` is false for the legacy slSetTag, which has no token.
const sl::ResourceTag* RewriteTags(uint32_t viewport, bool framed, uint32_t token, const sl::ResourceTag* tags,
    uint32_t count, sl::CommandBuffer* commandList, TagStorage& storage) noexcept;
}
