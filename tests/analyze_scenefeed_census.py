#!/usr/bin/env python3
"""SceneFeed Step 0: decide from a census whether SceneFeed could feed a frame generator.

Reads the census folders written by the read-only observer (format: CENSUS-FORMAT.md, version 1) and, for each session,
picks an audit image: the HDR scene colour when an RGBA16F first_read target qualifies (no HUD, no post-process blur), else
the final luma with screen-fixed content masked. The final luma's results are always kept beside it. It measures real motion
from the audit image, then tests every candidate:

  depth      the main depth target, its validity from its own dumps, first_read against present, reversed or not;
  velocity   each RG dump: a photometric audit (warp the previous luma along its vectors and see if that predicts the
             current luma, under sign, Y flip and unit hypotheses), with the regression against block-matched motion beside it;
  matrices   constant-buffer matrices found by value, judged by the same warp using per-texel depth;
  camera     the nine-unknown solve from depth and image alone, judged against measured motion and by the same warp;
  passes     pass counts, deferred contexts, MSAA and motion-blur candidates.

The verdict names the best motion source from the design's table (2 full velocity, 3 object velocity plus camera,
4 camera from matrices, 5 camera solved) and an overall go, no_go or inconclusive. No moving-camera data is
inconclusive, never a pass or a failure. Missing or corrupt data is reported as such.

Usage: python tests/analyze_scenefeed_census.py <census folder> [--json out.json]
       python tests/analyze_scenefeed_census.py --self-test

<census folder> is one census-* folder, or a folder holding several. Exit codes: 0 analyzed, 2 bad input, and
non-zero from --self-test on any failure. Dumps are untrusted input: nothing in them can crash the analyzer.
"""
from __future__ import annotations

import argparse
import contextlib
import io
import json
import math
import struct
import sys
import tempfile
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

import numpy as np

# ---------------------------------------------------------------------------------------------------------------------
# Thresholds. Everything here is echoed in the JSON report. Texel distances are for a 960-wide dump and scale with it.
# ---------------------------------------------------------------------------------------------------------------------

# The design's acceptance bar ("Accept, or refuse"), to be tuned on census data.
MIN_MOVING_FRAMES = 16          # Frames with real motion before any source can be accepted (hud_finder_policy.h's bar).
MIN_USABLE_TILES = 200          # Confident tiles a pair needs, and the fewest tiles any fit may rest on.
BASELINE_RATIO_MAX = 0.5        # A fit's error must be at most this share of the "no motion" error (the clear margin).
PAIR_PASS_SHARE_MIN = 0.7       # Share of a candidate's pairs that must beat the baseline on their own.

# Block matching.
REFERENCE_DUMP_WIDTH = 960      # Dump width the texel thresholds are written for.
TILE_SIZE = 16                  # Tile edge in dump texels: about 60x33 tiles at 960 wide.
PYRAMID_LEVELS = 3              # Coarsest search at 1/8 size, as in the design.
MIN_COARSE_WIDTH = 64           # Fewer pyramid levels are used when the coarsest level would be narrower than this.
MIN_DUMP_SIDE = 64              # Luma smaller than this has too few tiles to measure anything.
SEARCH_RADIUS_FRACTION = 0.10   # Coarse search radius as a share of width: 96 texels at 960, a very fast turn.
BLOCK_PER_LEVEL = (16, 11, 7, 5)  # Matching window in texels at each pyramid level, finest first.
REFINE_RADIUS = 2               # Search radius around the propagated vector at each finer level.
COARSE_MOTION_PENALTY = 0.01    # Cost per texel of coarse motion, so textureless tiles settle on zero.
LK_ITERATIONS = 3               # Gauss-Newton steps for the sub-texel part.
LK_MAX_SHIFT = 1.5              # A sub-texel step beyond this means the step failed; the integer match stands.
RUNNER_UP_RINGS = (3, 6)        # Distances (texels) at which a rival match is looked for.

# Tile confidence: texture * distinctness.
CONF_TEXTURE_HALF = 8.0         # Weakest-direction gradient energy (grey^2 per texel) that gives texture score 0.5.
CONF_COST_FLOOR = 1.0           # Grey levels added to both costs, so flat tiles score as indistinct.
CONF_DISTINCT_FULL = 0.4        # Best match this much below the runner-up (as a share) scores fully distinct.
CONF_MIN = 0.25                 # Tiles below this are not used at all.

# A pair is "moving" if enough confident tiles moved a meaningful amount.
MOVE_MIN_TEXELS = 1.0           # Smallest tile motion that counts.
MOVING_TILE_SHARE = 0.5         # Share of confident tiles that must have moved: a camera move shifts most of the picture.

# Fit acceptance.
INLIER_TEXELS = 1.5             # A tile is an inlier if its residual is within this ...
INLIER_RELATIVE = 0.15          # ... or within this share of its own motion, whichever is larger.
FIT_ERROR_MAX_TEXELS = 2.0      # Largest median residual any accepted source may have.
FIT_INLIER_SHARE_MIN = 0.6      # Fewest inliers an accepted matrix or camera solve may have.

# Velocity candidates.
VELOCITY_R2_MIN = 0.9           # R-squared over the inlier tiles.
VELOCITY_INLIER_SHARE_MIN = 0.7  # Inliers among non-marker tiles.
VELOCITY_MARKER_MIN_PAIRS = 4   # Pairs an object-velocity texture needs: moving objects are not always on screen.
PAIR_MIN_TILES = 16             # A pair with fewer usable velocity tiles than this says nothing on its own.
POWER_GAIN_MAX = 0.75           # A power term must cut the median residual to this share of linear to count.
POWER_GRID = (0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0, 2.5, 3.0)  # Decode exponents tried; 2 undoes a square root.
POWER_BIAS_CANDIDATES = (0.0, 127.0 / 255.0, 0.5, 128.0 / 255.0, 32767.0 / 65535.0, 32768.0 / 65535.0)
UNITS_TOLERANCE = 0.12          # How close the X/Y scale ratio must be to 1 (pixels) or the aspect ratio (UV).
MARKER_MIN_SHARE = 0.05         # An exact value on at least this share of texels may be a "no data" marker.
MARKER_MAX_FOLLOW_SHARE = 0.5   # It is a marker if fewer than this share of its tiles follow the fit.
MARKER_MAX_CANDIDATES = 4       # Exact values tested as markers, largest share first.
MAX_VELOCITY_CANDIDATES = 16    # RG resources analyzed per session, most dumped first.
LINE_HYPOTHESES = 400           # Seeded two-point line hypotheses before IRLS.
FIT_SEED = 0x5CE4EFD            # Seed for every fit: the same input always gives the same report.

# Matrices.
MATRIX_KEEP = 5                 # Best candidates kept in the report.
MATRIX_MAX_COND = 1e10          # Matrices worse conditioned than this are not inverted.
MATRIX_MAX_ELEMENT = 1e9        # Larger elements are not a camera; the record is rejected.
MATRIX_RECORD_CAP = 256         # The observer keeps at most this many matrices a frame (CENSUS-FORMAT.md), so a full list may omit the camera.
MATRIX_VALUE_TOP = 12           # Finalist values per frame judged on the full lattice: the search bound.
MATRIX_SCREEN_SAMPLES = 3000    # Texels used to screen every changed value (at most 256 per frame) for the finalists.
MATRIX_NEAR_TOP = 4             # Distinct near-identity values tested per frame.
MATRIX_PAIR_MAX_DISTANCE = 0.5  # Largest relative change between a frame's matrix and its nearest in the previous frame.
#                                 A 6 degree turn in one frame moves a normalized camera matrix by about 0.15.

# Camera solve.
HFOV_MIN_DEG = 40.0             # Horizontal field-of-view search range, from the design.
HFOV_MAX_DEG = 120.0
HFOV_COARSE_STEP_DEG = 5.0
HFOV_FINE_STEP_DEG = 1.0
SOLVE_MAX_SEARCH_PAIRS = 32     # Pairs used to search the focal length, evenly spaced.
SOLVE_REFINE_ITERATIONS = 4     # Rotation refinements, which fast turns need.
SOLVE_IRLS_ITERATIONS = 6
FOCAL_DETERMINED_GAIN = 1.3     # Worst/best search score needed to call the focal length determined.

# Whether depth earned its place: on pairs a constant-depth model cannot explain, depth must explain them.
DEPTH_TEST_QUANTILE = 75.0      # Parallax is on surfaces away from the dominant depth, which a median residual hides.
DEPTH_TEST_MIN_TEXELS = 1.0     # A constant-depth model must leave at least this residual at that quantile ...
DEPTH_TEST_MIN_BASE_SHARE = 0.1  # ... and at least this share of the motion, for the pair to test depth.
DEPTH_CONFIRM_GAIN = 0.6        # Depth is confirmed on a pair if it cuts that residual to this share.
DEPTH_CONTRADICT_GAIN = 1.1     # Depth contradicts on a pair only if it makes that residual worse by this factor.
DEPTH_CONFIRM_SHARE = 0.6       # Share of testing pairs that must confirm, or must contradict, to say so.
DEPTH_MIN_TESTING_PAIRS = 4     # Fewer testing pairs than this leaves depth untested.

# Depth structure.
DEPTH_CHANGE_EPS = 1e-6         # first_read and present texels further apart than this count as changed.
DEPTH_LATE_RISK_SHARE = 0.02    # Changed share above this is a risk of copying depth too late.
DEPTH_MIN_FINITE_SHARE = 0.99   # A usable depth dump is almost entirely finite.
DEPTH_MIN_RANGE = 1e-6          # A dump spanning less than this is constant.
DEPTH_VALID_DUMP_SHARE = 0.5    # Share of main depth dumps that must look like depth.
DEPTH_ASPECT_TOLERANCE = 0.02   # Main depth aspect ratio against the luma's.
DEPTH_TILE_SAMPLES = 5          # A tile's depth is the median of this many samples squared.
DEPTH_FAR_BAND = 0.1            # Width of the bands at 0 and 1 for the reversed-depth histogram.
DEPTH_FAR_BAND_MIN_SHARE = 0.2  # The dominant band must hold at least this share ...
DEPTH_FAR_BAND_DOMINANCE = 2.0  # ... and this many times the other band's.

# Data quality.
MAX_BAD_DUMP_SHARE = 0.2        # With more bad dumps than this, a failure to find a source is not a no_go.

# Scene colour as the audit image: the HDR target read before TAA, tone mapping, motion blur and the UI.
SCENE_FORMAT = 10               # R16G16B16A16_FLOAT, as dumped with its R and G channels.
SCENE_SAMPLE_DUMPS = 6          # Dumps inspected per target: the time bound.
SCENE_MIN_PAIR_SHARE = 0.5      # It must be dumped on both frames of at least this share of pairs to serve as the session's image.
SCENE_MIN_LOG_SPAN = 0.1        # Smallest log-luminance range stretched to full scale: about a 10% range of light.
#                                 A narrower picture is left dim, because stretching it would only amplify render noise.
SCENE_FLAT_BAND = 2.0           # Levels around the median that count as flat ...
SCENE_MAX_FLAT_SHARE = 0.8      # ... and the share of texels there at which a target is mostly flat.
SCENE_MAX_EXACT_SHARE = 0.5     # A target this dominated by one exact value is cleared, not lit.
SCENE_MIN_DETAIL = 1.5          # Mean absolute gradient, levels per texel on both axes: a lit scene is several times this,
#                                 and a flat target or one holding only smooth noise is far below it.
SCENE_MAX_NEGATIVE_SHARE = 0.02 # Light is not negative; a vector field is, on about half its texels.
SCENE_MIN_CHANNEL_CORRELATION = 0.5  # R and G of a picture move together; the two axes of a vector field do not.

# Static screen content: HUD and held tools sit still while the world moves, and lure the block matcher to zero motion.
STATIC_MAX_FRAMES = 64          # Luma dumps used, evenly spaced across the session: the memory and time bound.
STATIC_MIN_FRAMES = 6           # Fewer dumps than this cannot show what stays put.
STATIC_ABS_SPREAD = 3.0         # 10th to 90th percentile luma range of a static texel. Static UI is box-averaged and
#                                 rounded to 8 bits, so it moves a level or two; synthetic grain (sigma 0.8) stays inside.
STATIC_REL_SPREAD = 0.15        # Or this share of the picture's spread: an element at 85% opacity varies by 15% of the world.
STATIC_MIN_PICTURE_SPREAD = 8.0 # If the picture itself changes less than this (a still camera), "static" means nothing.
STATIC_EDGE_MIN = 6.0           # Persistent structure: a high-pass value of at least this many levels on average ...
STATIC_EDGE_CONSISTENCY = 2.0   # ... and this many times its own deviation. A HUD edge survives whatever is behind it;
#                                 world texture averages toward zero across bursts, with a deviation far above its mean.
STATIC_MAX_SHARE = 0.6          # If more of the screen than this is static and has structure, it is not an overlay: nothing is masked.
#                                 Flat areas (sky, black bars) do not count: they barely change, but cannot lure a matcher.
STATIC_STRUCTURE_MIN = 1.0      # Mean high-pass magnitude (levels) around a texel for it to count as having structure:
#                                 above the 8-bit rounding of a smooth gradient, below the faintest HUD edge.
STATIC_DILATE = 2               # Texels added around the mask, for anti-aliased edges.
STATIC_TILE_SHARE = 0.1         # A tile this static is dropped: 26 of 256 texels of HUD edge outweigh blurred world texture.

# Photometric audit: warp the previous luma along a prediction and see whether it becomes the current luma.
PHOTO_STRIDE = 4                # Every 4th texel each way: about 32,000 samples at 960x540, the run-time bound.
PHOTO_MIN_SAMPLES = 1000        # Fewest texels that can judge a prediction.
PHOTO_BLUR_RADIUS = 3           # Both images are low-passed with a 7-texel box first. Shimmer, particles and differing motion
#                                 blur between two frames do not move with the camera; the picture's larger structure does.
PHOTO_NOISE_FLOOR = 1.5         # Mean absolute luma levels the unwarped error must exceed at the least. Two frames of one
#                                 picture differ by rounding and grain: synthetic grain of sigma 0.8 gives about 0.9.
PHOTO_NOISE_GAIN = 2.0          # The floor is also this many times what the capture's own still pairs show. Animated water
#                                 and particles change a still picture, and a "motion" below that level proves nothing.
PHOTO_MIN_CLAIM_TEXELS = 1.0    # A prediction must claim at least this median motion (the MOVE_MIN_TEXELS bar).
PHOTO_EXACT_STILL_SHARE = 0.5   # If at least this much of a texture is one exact value and those texels are not changing, the
#                                 texture is saying the camera is still; its non-zero texels are objects, so the pair proves nothing.
PHOTO_MIN_INSIDE_SHARE = 0.5    # A prediction that throws half the picture out of frame has not predicted it.
PHOTO_PAIR_RATIO_MAX = 0.8      # Warped error over unwarped error for a pair to be won. See PHOTO_WIN_NOTE for the evidence.
PHOTO_TIE_MARGIN = 1.05         # Hypotheses within this factor of a pair's best all win it, so vertical motion ties sign X.
PHOTO_WIN_SHARE_MIN = 0.7       # Share of its counted pairs one hypothesis must win ("most"; the same bar as PAIR_PASS_SHARE_MIN).
PHOTO_SCALE_PROBES = (0.75, 1.33)  # A correct scale beats these. A texture merely correlated with motion does not.
PHOTO_SCALE_TOLERANCE = 1.03    # The scale probes must not beat the winner by more than this factor ...
PHOTO_SCALE_OK_SHARE = 0.5      # ... on at least this share of its counted pairs.
PHOTO_WIN_NOTE = ("self-test: correct hypotheses reach ratios below 0.5 on sharp frames and under 40-texel blur, "
                  "while random, wrong-axis and decoy textures stay above 0.9")

THRESHOLD_NAMES = (
    "MIN_MOVING_FRAMES", "MIN_USABLE_TILES", "BASELINE_RATIO_MAX", "PAIR_PASS_SHARE_MIN", "REFERENCE_DUMP_WIDTH",
    "TILE_SIZE", "PYRAMID_LEVELS", "MIN_COARSE_WIDTH", "MIN_DUMP_SIDE", "SEARCH_RADIUS_FRACTION", "BLOCK_PER_LEVEL",
    "REFINE_RADIUS", "COARSE_MOTION_PENALTY", "LK_ITERATIONS", "LK_MAX_SHIFT", "RUNNER_UP_RINGS", "CONF_TEXTURE_HALF",
    "CONF_COST_FLOOR", "CONF_DISTINCT_FULL", "CONF_MIN", "MOVE_MIN_TEXELS", "MOVING_TILE_SHARE", "INLIER_TEXELS",
    "INLIER_RELATIVE", "FIT_ERROR_MAX_TEXELS", "FIT_INLIER_SHARE_MIN", "VELOCITY_R2_MIN", "VELOCITY_INLIER_SHARE_MIN",
    "VELOCITY_MARKER_MIN_PAIRS", "PAIR_MIN_TILES", "POWER_GAIN_MAX", "POWER_GRID", "POWER_BIAS_CANDIDATES",
    "UNITS_TOLERANCE", "MARKER_MIN_SHARE", "MARKER_MAX_FOLLOW_SHARE", "MARKER_MAX_CANDIDATES",
    "MAX_VELOCITY_CANDIDATES", "LINE_HYPOTHESES", "FIT_SEED", "MATRIX_KEEP", "MATRIX_MAX_COND", "MATRIX_MAX_ELEMENT",
    "MATRIX_RECORD_CAP", "MATRIX_VALUE_TOP", "MATRIX_NEAR_TOP", "MATRIX_PAIR_MAX_DISTANCE", "HFOV_MIN_DEG", "HFOV_MAX_DEG",
    "HFOV_COARSE_STEP_DEG", "HFOV_FINE_STEP_DEG", "SOLVE_MAX_SEARCH_PAIRS", "SOLVE_REFINE_ITERATIONS",
    "SOLVE_IRLS_ITERATIONS", "FOCAL_DETERMINED_GAIN", "DEPTH_TEST_QUANTILE", "DEPTH_TEST_MIN_TEXELS",
    "DEPTH_TEST_MIN_BASE_SHARE", "DEPTH_CONFIRM_GAIN", "DEPTH_CONTRADICT_GAIN", "DEPTH_CONFIRM_SHARE",
    "DEPTH_MIN_TESTING_PAIRS", "DEPTH_CHANGE_EPS", "DEPTH_LATE_RISK_SHARE", "DEPTH_MIN_FINITE_SHARE",
    "DEPTH_MIN_RANGE", "DEPTH_VALID_DUMP_SHARE", "DEPTH_ASPECT_TOLERANCE", "DEPTH_TILE_SAMPLES", "DEPTH_FAR_BAND",
    "DEPTH_FAR_BAND_MIN_SHARE", "DEPTH_FAR_BAND_DOMINANCE", "MAX_BAD_DUMP_SHARE", "SCENE_FORMAT", "SCENE_SAMPLE_DUMPS", "SCENE_MIN_PAIR_SHARE",
    "SCENE_MIN_LOG_SPAN", "SCENE_FLAT_BAND", "SCENE_MAX_FLAT_SHARE", "SCENE_MAX_EXACT_SHARE", "SCENE_MIN_DETAIL", "SCENE_MAX_NEGATIVE_SHARE",
    "SCENE_MIN_CHANNEL_CORRELATION", "STATIC_MAX_FRAMES",
    "STATIC_MIN_FRAMES", "STATIC_ABS_SPREAD", "STATIC_REL_SPREAD", "STATIC_MIN_PICTURE_SPREAD", "STATIC_EDGE_MIN",
    "STATIC_EDGE_CONSISTENCY", "STATIC_MAX_SHARE", "STATIC_STRUCTURE_MIN", "STATIC_DILATE", "STATIC_TILE_SHARE", "PHOTO_STRIDE",
    "PHOTO_MIN_SAMPLES", "PHOTO_BLUR_RADIUS", "PHOTO_NOISE_FLOOR", "PHOTO_NOISE_GAIN", "PHOTO_MIN_CLAIM_TEXELS", "PHOTO_EXACT_STILL_SHARE",
    "PHOTO_MIN_INSIDE_SHARE", "MATRIX_SCREEN_SAMPLES",
    "PHOTO_PAIR_RATIO_MAX", "PHOTO_TIE_MARGIN", "PHOTO_WIN_SHARE_MIN", "PHOTO_SCALE_PROBES", "PHOTO_SCALE_TOLERANCE",
    "PHOTO_SCALE_OK_SHARE", "PHOTO_WIN_NOTE",
)

SOURCE_NAMES = {2: "full velocity", 3: "object velocity plus camera", 4: "camera from matrices", 5: "camera solved"}

# ---------------------------------------------------------------------------------------------------------------------
# Format constants and limits on untrusted input.
# ---------------------------------------------------------------------------------------------------------------------

REPORT_VERSION = 1
FORMAT_VERSION = 1
CENSUS_FILE = "census.jsonl"
DUMP_MAGIC = b"SFDUMP1\0"
DUMP_HEADER = struct.Struct("<8s8I3Q")  # magic, kind, w, h, src_w, src_h, src_format, decimation, pass, frame, id, 0.
KIND_CODES = {"luma": 0, "depth": 1, "rg": 2}
KIND_NAMES = {code: name for name, code in KIND_CODES.items()}
KIND_LAYOUT = {"luma": ("<u1", 1, 1), "depth": ("<f4", 1, 4), "rg": ("<f4", 2, 8)}  # dtype, components, bytes per texel.
DUMP_WHEN = ("first_read", "present")

MAX_JSONL_LINE_BYTES = 64 * 1024 * 1024
MAX_DUMP_SIDE = 16384
MAX_DUMP_TEXELS = 1 << 23  # More than a full 4K surface, far above what the observer writes.
MAX_PROBLEMS_LISTED = 40
MAX_TEXT_FIELD = 512

# DXGI formats that can hold scene colour: four-channel and shared-exponent/11-11-10. Not R, RG or depth.
COLOUR_FORMATS = frozenset({1, 2, 3, 4, 9, 10, 11, 12, 13, 14, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 67, 87, 88, 89,
                            90, 91, 92, 93})

BLUR_CANNOT_SHOW = [
    "whether a candidate removes detail only along the direction of motion (needs its input and output pixels)",
    "whether a candidate's output diverges from its input with camera speed (needs its input and output pixels)",
    "history reads on frames whose previous frame has no timeline record (those stay unchecked)",
    "what a shader does: a pass records only the shader ids of its first draw",
]
BLUR_D3D12_REASON = "not available on D3D12: shader bindings are not tracked, so psrv and csrv are empty and mean unknown"


def thresholds_report() -> dict[str, Any]:
    return {name: globals()[name] for name in THRESHOLD_NAMES}


# ---------------------------------------------------------------------------------------------------------------------
# Small helpers.
# ---------------------------------------------------------------------------------------------------------------------


def int_field(record: Any, key: str, low: int | None = None, high: int | None = None) -> int | None:
    if not isinstance(record, dict):
        return None
    value = record.get(key)
    if isinstance(value, bool) or not isinstance(value, int):
        return None
    if low is not None and value < low:
        return None
    if high is not None and value > high:
        return None
    return value


def float_field(record: Any, key: str) -> float | None:
    if not isinstance(record, dict):
        return None
    value = record.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    try:
        number = float(value)
    except OverflowError:
        return None
    return number if math.isfinite(number) else None


def str_field(record: Any, key: str) -> str | None:
    if not isinstance(record, dict):
        return None
    value = record.get(key)
    return value[:MAX_TEXT_FIELD] if isinstance(value, str) else None


def id_list(value: Any) -> list[int]:
    """Resource ids from a list, dropping anything that is not a non-negative integer."""
    if not isinstance(value, list):
        return []
    return [item for item in value if isinstance(item, int) and not isinstance(item, bool) and item >= 0]


def slot_ids(value: Any) -> list[int]:
    """Resource ids from a list of [slot, id] pairs."""
    if not isinstance(value, list):
        return []
    out = []
    for item in value:
        if isinstance(item, list) and len(item) == 2:
            rid = item[1]
            if isinstance(rid, int) and not isinstance(rid, bool) and rid >= 0:
                out.append(rid)
    return out


def share(part: float, whole: float) -> float:
    return float(part) / float(whole) if whole else 0.0


def median_or(values: Any, default: float = 0.0) -> float:
    data = np.asarray(values, dtype=np.float64)
    data = data[np.isfinite(data)]
    return float(np.median(data)) if data.size else default


def texel_scale(width: int) -> float:
    return width / REFERENCE_DUMP_WIDTH


def inlier_tolerance(motion: np.ndarray, scale: float) -> np.ndarray:
    return np.maximum(INLIER_TEXELS * scale, INLIER_RELATIVE * motion)


def signed_power(values: np.ndarray, power: float) -> np.ndarray:
    return np.sign(values) * np.abs(values) ** power


def subsample(count: int, limit: int) -> np.ndarray:
    """Evenly spaced indices, deterministic."""
    if count <= limit:
        return np.arange(count)
    return np.linspace(0, count - 1, limit).astype(np.int64)


# ---------------------------------------------------------------------------------------------------------------------
# Reading the census.
# ---------------------------------------------------------------------------------------------------------------------


@dataclass
class DumpRef:
    file: str
    kind: str
    resource: int
    when: str
    w: int
    h: int
    src_w: int
    src_h: int
    src_format: int
    decimation: int
    burst: int
    index: int
    frame: int
    status: str = "unchecked"
    reason: str = ""


@dataclass
class Census:
    folder: Path
    name: str
    fatal: str = ""
    session: dict | None = None
    refused: dict | None = None
    timelines: list = field(default_factory=list)
    bursts: dict = field(default_factory=dict)
    stats: list = field(default_factory=list)
    counts: Counter = field(default_factory=Counter)
    problems: list = field(default_factory=list)
    problems_total: int = 0

    def problem(self, where: str, what: str) -> None:
        self.problems_total += 1
        if len(self.problems) < MAX_PROBLEMS_LISTED:
            self.problems.append({"where": where[:MAX_TEXT_FIELD], "what": what[:MAX_TEXT_FIELD]})


def _reject_json_constant(name: str) -> Any:
    raise ValueError(f"non-finite JSON constant {name}")


def read_census(folder: Path) -> Census:
    census = Census(folder=folder, name=folder.name)
    path = folder / CENSUS_FILE
    try:
        handle = open(path, "rb")
    except OSError as exc:
        census.fatal = f"cannot open {CENSUS_FILE}: {exc.__class__.__name__}"
        return census
    with handle:
        line_number = 0
        first_record = True
        while True:
            try:
                raw = handle.readline(MAX_JSONL_LINE_BYTES + 1)
            except OSError as exc:
                census.problem(CENSUS_FILE, f"read failed at line {line_number + 1}: {exc.__class__.__name__}")
                break
            if not raw:
                break
            line_number += 1
            census.counts["lines"] += 1
            if len(raw) > MAX_JSONL_LINE_BYTES:
                while raw and not raw.endswith(b"\n"):
                    raw = handle.readline(MAX_JSONL_LINE_BYTES + 1)
                census.counts["bad_lines"] += 1
                census.problem(CENSUS_FILE, f"line {line_number} is longer than the limit")
                continue
            text = raw.strip()
            if not text:
                census.counts["blank_lines"] += 1
                continue
            try:
                record = json.loads(text, parse_constant=_reject_json_constant)
            except (ValueError, RecursionError):
                census.counts["bad_lines"] += 1
                census.problem(CENSUS_FILE, f"line {line_number} is not valid JSON")
                continue
            if not isinstance(record, dict):
                census.counts["bad_lines"] += 1
                census.problem(CENSUS_FILE, f"line {line_number} is not a JSON object")
                continue
            kind = record.get("type")
            if kind == "session":
                census.counts["session"] += 1
                if census.session is None:
                    census.session = record
                    if not first_record:
                        census.problem(CENSUS_FILE, f"session record is on line {line_number}, not the first")
                else:
                    census.problem(CENSUS_FILE, f"extra session record on line {line_number} ignored")
            elif kind == "refused":
                census.counts["refused"] += 1
                if census.refused is None:
                    census.refused = record
            elif kind == "stats":
                census.counts["stats"] += 1
                census.stats.append(record)
            elif kind == "timeline":
                if int_field(record, "frame", 0) is None:
                    census.counts["bad_lines"] += 1
                    census.problem(CENSUS_FILE, f"timeline on line {line_number} has no valid frame")
                else:
                    census.counts["timeline"] += 1
                    census.timelines.append(record)
            elif kind == "burst":
                burst = int_field(record, "burst", 0)
                index = int_field(record, "index", 0, 2)
                frame = int_field(record, "frame", 0)
                if burst is None or index is None or frame is None or not isinstance(record.get("dumps"), list):
                    census.counts["bad_lines"] += 1
                    census.problem(CENSUS_FILE, f"burst on line {line_number} is malformed")
                else:
                    census.counts["burst"] += 1
                    frames = census.bursts.setdefault(burst, {})
                    if index in frames:
                        census.problem(CENSUS_FILE, f"duplicate burst {burst} frame {index} on line {line_number} ignored")
                    else:
                        frames[index] = record
            else:
                census.counts["unknown"] += 1
            first_record = False
    return census


def is_plain_dump_name(name: str) -> bool:
    if not name or len(name) > 255 or not name.lower().endswith(".bin"):
        return False
    if any(ch in name for ch in '/\\:\0') or name in (".", ".."):
        return False
    return True


def parse_dump_record(item: dict, burst: int, index: int, frame: int) -> DumpRef | str:
    """A DumpRef, or the reason this dumps entry is not a valid record."""
    name = str_field(item, "file")
    if name is None:
        return "no file name"
    kind = item.get("kind")
    if not isinstance(kind, str) or kind not in KIND_CODES:
        return "unknown kind"
    when = item.get("when")
    if not isinstance(when, str) or when not in DUMP_WHEN:
        return "unknown when"
    resource = int_field(item, "resource", 0)
    w = int_field(item, "w", 1, MAX_DUMP_SIDE)
    h = int_field(item, "h", 1, MAX_DUMP_SIDE)
    src_w = int_field(item, "src_w", 1)
    src_h = int_field(item, "src_h", 1)
    src_format = int_field(item, "src_format", 0)
    decimation = int_field(item, "decimation", 1)
    if None in (resource, w, h, src_w, src_h, src_format, decimation):
        return "a numeric field is missing or out of range"
    if not is_plain_dump_name(name):
        return "unsafe file name"
    return DumpRef(file=name, kind=str(kind), resource=int(resource), when=str(when), w=int(w), h=int(h),
                   src_w=int(src_w), src_h=int(src_h), src_format=int(src_format), decimation=int(decimation),
                   burst=burst, index=index, frame=frame)


def validate_dump_file(folder: Path, ref: DumpRef) -> None:
    """Sets ref.status from the file's size and header, without reading its pixels."""
    path = folder / ref.file
    try:
        if not path.is_file():
            ref.status, ref.reason = "missing", "file does not exist"
            return
        size = path.stat().st_size
        with open(path, "rb") as handle:
            raw = handle.read(DUMP_HEADER.size)
    except OSError as exc:
        ref.status, ref.reason = "corrupt", f"unreadable: {exc.__class__.__name__}"
        return
    if len(raw) < DUMP_HEADER.size:
        ref.status, ref.reason = "corrupt", f"truncated header: {len(raw)} bytes"
        return
    magic, kind, w, h, src_w, src_h, src_format, decimation, _pass, frame, resource, _reserved = DUMP_HEADER.unpack(raw)
    if magic != DUMP_MAGIC:
        ref.status, ref.reason = "corrupt", "bad magic"
        return
    name = KIND_NAMES.get(kind)
    if name is None:
        ref.status, ref.reason = "corrupt", f"unknown kind {kind}"
        return
    if not (1 <= w <= MAX_DUMP_SIDE and 1 <= h <= MAX_DUMP_SIDE and w * h <= MAX_DUMP_TEXELS):
        ref.status, ref.reason = "corrupt", f"implausible size {w}x{h}"
        return
    if decimation < 1:
        ref.status, ref.reason = "corrupt", "zero decimation"
        return
    if abs(w * decimation - src_w) > decimation or abs(h * decimation - src_h) > decimation:
        ref.status, ref.reason = "corrupt", "size does not match source size and decimation"
        return
    expected = DUMP_HEADER.size + w * h * KIND_LAYOUT[name][2]
    if size < expected:
        ref.status, ref.reason = "corrupt", f"truncated: {size} of {expected} bytes"
        return
    if size > expected:
        ref.status, ref.reason = "corrupt", f"oversized: {size} of {expected} bytes"
        return
    if (name, w, h, resource, frame, src_format) != (ref.kind, ref.w, ref.h, ref.resource, ref.frame, ref.src_format):
        ref.status, ref.reason = "corrupt", "header does not match its census record"
        return
    ref.status = "ok"


def read_dump_pixels(folder: Path, ref: DumpRef) -> np.ndarray | None:
    dtype, components, _ = KIND_LAYOUT[ref.kind]
    count = ref.w * ref.h * components
    try:
        with open(folder / ref.file, "rb") as handle:
            handle.seek(DUMP_HEADER.size)
            data = np.fromfile(handle, dtype=dtype, count=count)
    except (OSError, ValueError, MemoryError) as exc:
        ref.status, ref.reason = "corrupt", f"read failed: {exc.__class__.__name__}"
        return None
    if data.size != count:
        ref.status, ref.reason = "corrupt", f"short read: {data.size} of {count} values"
        return None
    return data.reshape((ref.h, ref.w) if components == 1 else (ref.h, ref.w, 2))


class DumpLoader:
    """Loads pixels on demand; cleared between bursts so memory stays bounded."""

    def __init__(self, folder: Path) -> None:
        self.folder = folder
        self.cache: dict[str, np.ndarray] = {}

    def clear(self) -> None:
        self.cache.clear()

    def get(self, ref: DumpRef | None) -> np.ndarray | None:
        if ref is None or ref.status != "ok":
            return None
        cached = self.cache.get(ref.file)
        if cached is not None:
            return cached
        pixels = read_dump_pixels(self.folder, ref)
        if pixels is not None:
            self.cache[ref.file] = pixels
        return pixels


@dataclass
class DumpAudit:
    refs: list = field(default_factory=list)
    entries: int = 0
    invalid: int = 0
    skipped: Counter = field(default_factory=Counter)
    skipped_resources: dict = field(default_factory=dict)
    invalid_listed: list = field(default_factory=list)


def audit_dumps(census: Census) -> DumpAudit:
    audit = DumpAudit()
    seen_files: set[str] = set()
    for burst in sorted(census.bursts):
        for index in sorted(census.bursts[burst]):
            record = census.bursts[burst][index]
            frame = int(record["frame"])
            for item in record["dumps"]:
                audit.entries += 1
                if not isinstance(item, dict):
                    audit.invalid += 1
                    census.problem(f"burst {burst} frame {index}", "dumps entry is not an object")
                    continue
                skipped = item.get("skipped")
                if skipped is not None:
                    reason = str(skipped)[:MAX_TEXT_FIELD]
                    audit.skipped[reason] += 1
                    resource = int_field(item, "resource", 0)
                    if resource is not None:
                        audit.skipped_resources.setdefault(resource, Counter())[reason] += 1
                    continue
                parsed = parse_dump_record(item, burst, index, frame)
                if isinstance(parsed, str):
                    audit.invalid += 1
                    census.problem(f"burst {burst} frame {index}", f"invalid dump record: {parsed}")
                    continue
                if parsed.file in seen_files:
                    audit.invalid += 1
                    census.problem(parsed.file, "named by more than one dump record")
                    continue
                seen_files.add(parsed.file)
                validate_dump_file(census.folder, parsed)
                audit.refs.append(parsed)
    return audit


def dump_counts(census: Census, audit: DumpAudit) -> dict[str, Any]:
    states = Counter(ref.status for ref in audit.refs)
    listed = [{"file": ref.file, "status": ref.status, "reason": ref.reason} for ref in audit.refs if ref.status != "ok"]
    orphans = 0
    try:
        named = {ref.file for ref in audit.refs}
        orphans = sum(1 for path in census.folder.glob("*.bin") if path.name not in named)
    except OSError:
        orphans = 0
    return {
        "total": audit.entries,
        "ok": states["ok"],
        "missing": states["missing"],
        "corrupt": states["corrupt"],
        "invalid_record": audit.invalid,
        "skipped": sum(audit.skipped.values()),
        "skipped_reasons": dict(sorted(audit.skipped.items())),
        "orphan_files": orphans,
        "problems_total": len(listed),
        "problems": listed[:MAX_PROBLEMS_LISTED],
    }


# ---------------------------------------------------------------------------------------------------------------------
# Static screen content.
# ---------------------------------------------------------------------------------------------------------------------


def box_sum(values: np.ndarray, radius: int) -> np.ndarray:
    """Sum over a (2 * radius + 1) square around each texel, clipped at the image edges."""
    height, width = values.shape
    integral = np.zeros((height + 1, width + 1), dtype=np.float64)
    integral[1:, 1:] = values.cumsum(0, dtype=np.float64).cumsum(1)
    y1 = np.clip(np.arange(height) - radius, 0, height)
    y2 = np.clip(np.arange(height) + radius + 1, 0, height)
    x1 = np.clip(np.arange(width) - radius, 0, width)
    x2 = np.clip(np.arange(width) + radius + 1, 0, width)
    return integral[y2][:, x2] - integral[y1][:, x2] - integral[y2][:, x1] + integral[y1][:, x1]


@dataclass
class StaticMask:
    static: np.ndarray | None  # (height, width), True on static content. None when nothing is masked.
    report: dict[str, Any]


def no_static_mask(reason: str, frames: int = 0, picture: float = 0.0, share_value: float = 0.0) -> StaticMask:
    return StaticMask(None, {"applied": False, "reason": reason, "frames_used": frames, "picture_spread": picture,
                             "threshold": None, "share": 0.0, "share_before_refusal": share_value})


def compute_static_mask(census: Census, audit: DumpAudit) -> StaticMask:
    """Texels that barely change across the session while the rest of the picture does."""
    refs = sorted((r for r in audit.refs if r.kind == "luma" and r.status == "ok"), key=lambda r: (r.burst, r.index, r.file))
    if not refs:
        return no_static_mask("no readable luma dumps")
    sizes = Counter((r.w, r.h) for r in refs)
    size = sorted(sizes.items(), key=lambda kv: (-kv[1], kv[0]))[0][0]
    matching = [r for r in refs if (r.w, r.h) == size]
    picks = [matching[int(i)] for i in subsample(len(matching), STATIC_MAX_FRAMES)]
    images: list[np.ndarray] = []
    high_sum: np.ndarray | None = None
    high_square: np.ndarray | None = None
    weights: np.ndarray | None = None
    for ref in picks:
        pixels = read_dump_pixels(census.folder, ref)
        if pixels is None:
            continue
        images.append(pixels)
        values = pixels.astype(np.float64)
        if weights is None or high_sum is None or high_square is None:
            weights = box_sum(np.ones(pixels.shape), 3)
            high_sum = np.zeros(pixels.shape)
            high_square = np.zeros(pixels.shape)
        high = values - box_sum(values, 3) / weights
        high_sum += high
        high_square += high * high
    count = len(images)
    if count < STATIC_MIN_FRAMES or high_sum is None or high_square is None:
        return no_static_mask(f"{count} luma dumps, needs {STATIC_MIN_FRAMES}", count)
    ordered = np.sort(np.stack(images), axis=0, kind="stable")
    spread = (ordered[(9 * (count - 1)) // 10].astype(np.float64) - ordered[(count - 1) // 10].astype(np.float64))
    picture = float(np.percentile(spread, 75.0))
    if picture < STATIC_MIN_PICTURE_SPREAD:
        return no_static_mask("the picture itself barely changes across the session", count, picture)
    threshold = max(STATIC_ABS_SPREAD, STATIC_REL_SPREAD * picture)
    mean_high = high_sum / count
    deviation = np.sqrt(np.maximum(high_square / count - mean_high * mean_high, 0.0))
    edges = (np.abs(mean_high) >= STATIC_EDGE_MIN) & (np.abs(mean_high) >= STATIC_EDGE_CONSISTENCY * deviation)
    static = (spread <= threshold) | edges
    structure = box_sum(np.abs(mean_high), 2) / box_sum(np.ones(static.shape), 2) >= STATIC_STRUCTURE_MIN
    structured_share = float((static & structure).mean())
    if structured_share > STATIC_MAX_SHARE:
        return no_static_mask(f"{structured_share:.2f} of the screen is static with structure, too much to be an overlay", count, picture, structured_share)
    static = box_sum(static.astype(np.float64), STATIC_DILATE) > 0.0
    return StaticMask(static, {"applied": True, "reason": "", "frames_used": count, "picture_spread": picture, "threshold": threshold,
                               "share": float(static.mean()), "share_before_refusal": structured_share, "structured_share": structured_share})


def fill_static(image: np.ndarray, static: np.ndarray) -> np.ndarray:
    """Replaces static texels with the local average of the rest, so no static edge is left to match against."""
    out = image.astype(np.float32)
    known = (~static).astype(np.float64)
    values = image.astype(np.float64) * known
    missing = static.copy()
    for radius in (8, 32, 128):
        if not missing.any():
            break
        weight = box_sum(known, radius)
        total = box_sum(values, radius)
        reached = missing & (weight > 0.0)
        out[reached] = (total[reached] / weight[reached]).astype(np.float32)
        missing &= ~reached
    if missing.any():
        out[missing] = float(image[~static].mean()) if (~static).any() else 0.0
    return out


# ---------------------------------------------------------------------------------------------------------------------
# Measured motion: coarse-to-fine block matching, current frame into the previous one.
# ---------------------------------------------------------------------------------------------------------------------


@dataclass
class TileGrid:
    nx: int
    ny: int
    x0: np.ndarray
    y0: np.ndarray
    cx: np.ndarray
    cy: np.ndarray


def make_tile_grid(width: int, height: int) -> TileGrid:
    nx = width // TILE_SIZE
    ny = height // TILE_SIZE
    left = (width - nx * TILE_SIZE) // 2 + np.arange(nx) * TILE_SIZE
    top = (height - ny * TILE_SIZE) // 2 + np.arange(ny) * TILE_SIZE
    x0, y0 = np.meshgrid(left, top)
    x0, y0 = x0.ravel().astype(np.int64), y0.ravel().astype(np.int64)
    return TileGrid(nx, ny, x0, y0, x0 + TILE_SIZE // 2, y0 + TILE_SIZE // 2)


@dataclass
class TileMotion:
    grid: TileGrid
    mx: np.ndarray
    my: np.ndarray
    confidence: np.ndarray


def pyramid_down(image: np.ndarray) -> np.ndarray:
    h, w = image.shape[0] // 2 * 2, image.shape[1] // 2 * 2
    return (image[:h:2, :w:2] + image[1:h:2, :w:2] + image[:h:2, 1:w:2] + image[1:h:2, 1:w:2]) * 0.25


def coarse_search(cur: np.ndarray, prev: np.ndarray, cx: np.ndarray, cy: np.ndarray, block: int,
                  radius: int) -> tuple[np.ndarray, np.ndarray]:
    """Exhaustive search at the coarsest level, using an integral image of the difference for each displacement."""
    h, w = cur.shape
    half = block // 2
    area = block * block
    best = np.full(cx.size, np.inf)
    best_dx = np.zeros(cx.size, dtype=np.int64)
    best_dy = np.zeros(cx.size, dtype=np.int64)
    offsets = sorted((dx * dx + dy * dy, dy, dx) for dy in range(-radius, radius + 1) for dx in range(-radius, radius + 1))
    for _, dy, dx in offsets:
        xa, xb = max(0, -dx), min(w, w - dx)
        ya, yb = max(0, -dy), min(h, h - dy)
        if xb - xa < block or yb - ya < block:
            continue
        diff = np.abs(cur[ya:yb, xa:xb] - prev[ya + dy:yb + dy, xa + dx:xb + dx])
        integral = np.zeros((yb - ya + 1, xb - xa + 1), dtype=np.float64)
        integral[1:, 1:] = diff.cumsum(0).cumsum(1)
        x1, y1 = cx - half - xa, cy - half - ya
        x2, y2 = x1 + block, y1 + block
        valid = (x1 >= 0) & (y1 >= 0) & (x2 <= xb - xa) & (y2 <= yb - ya)
        cost = np.full(cx.size, np.inf)
        cost[valid] = (integral[y2[valid], x2[valid]] - integral[y1[valid], x2[valid]]
                       - integral[y2[valid], x1[valid]] + integral[y1[valid], x1[valid]]) / area
        cost += COARSE_MOTION_PENALTY * (abs(dx) + abs(dy))
        better = cost < best
        best[better], best_dx[better], best_dy[better] = cost[better], dx, dy
    return best_dx, best_dy


def block_offsets(block: int, stride: int) -> tuple[np.ndarray, np.ndarray]:
    span = np.arange(block) - block // 2
    yy, xx = np.meshgrid(span, span, indexing="ij")
    if stride > 1:
        keep = ((xx + yy) % stride) == 0
        return xx[keep], yy[keep]
    return xx.ravel(), yy.ravel()


def block_positions(cx: np.ndarray, cy: np.ndarray, block: int, stride: int, width: int,
                    height: int) -> tuple[np.ndarray, np.ndarray]:
    ox, oy = block_offsets(block, stride)
    half = block // 2
    ccx = np.clip(cx, half, width - 1 - (block - half - 1))
    ccy = np.clip(cy, half, height - 1 - (block - half - 1))
    return ccx[:, None] + ox[None, :], ccy[:, None] + oy[None, :]


def match_cost(block: np.ndarray, prev: np.ndarray, x: np.ndarray, y: np.ndarray, dx: np.ndarray,
               dy: np.ndarray) -> np.ndarray:
    """Mean absolute difference with each block's mean removed, so an exposure change costs nothing."""
    h, w = prev.shape
    px = x + dx[:, None]
    py = y + dy[:, None]
    inside = (px.min(1) >= 0) & (px.max(1) < w) & (py.min(1) >= 0) & (py.max(1) < h)
    other = prev[np.clip(py, 0, h - 1), np.clip(px, 0, w - 1)]
    other = other - other.mean(1, keepdims=True)
    cost = np.abs(block - other).mean(1)
    cost[~inside] = np.inf
    return cost


def neighbour_field(values: np.ndarray, ay: int, ax: int) -> np.ndarray:
    out = values.copy()
    if ay == 1:
        out[1:] = values[:-1]
    elif ay == -1:
        out[:-1] = values[1:]
    if ax == 1:
        out[:, 1:] = values[:, :-1]
    elif ax == -1:
        out[:, :-1] = values[:, 1:]
    return out


def refine_level(cur: np.ndarray, prev: np.ndarray, cx: np.ndarray, cy: np.ndarray, start_dx: np.ndarray,
                 start_dy: np.ndarray, grid: TileGrid, block: int, stride: int
                 ) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    h, w = cur.shape
    x, y = block_positions(cx, cy, block, stride, w, h)
    reference = cur[y, x]
    reference = reference - reference.mean(1, keepdims=True)
    best_dx, best_dy = start_dx.copy(), start_dy.copy()
    best = match_cost(reference, prev, x, y, best_dx, best_dy)
    # A neighbour's coarse vector rescues tiles at motion boundaries.
    field_dx, field_dy = start_dx.reshape(grid.ny, grid.nx), start_dy.reshape(grid.ny, grid.nx)
    for ay, ax in ((0, 1), (0, -1), (1, 0), (-1, 0)):
        dx = neighbour_field(field_dx, ay, ax).ravel()
        dy = neighbour_field(field_dy, ay, ax).ravel()
        cost = match_cost(reference, prev, x, y, dx, dy)
        better = cost < best
        best[better], best_dx[better], best_dy[better] = cost[better], dx[better], dy[better]
    centre_dx, centre_dy = best_dx.copy(), best_dy.copy()
    for oy in range(-REFINE_RADIUS, REFINE_RADIUS + 1):
        for ox in range(-REFINE_RADIUS, REFINE_RADIUS + 1):
            if ox == 0 and oy == 0:
                continue
            dx, dy = centre_dx + ox, centre_dy + oy
            cost = match_cost(reference, prev, x, y, dx, dy)
            better = cost < best
            best[better], best_dx[better], best_dy[better] = cost[better], dx[better], dy[better]
    return best_dx, best_dy, best


def bilinear_sample(image: np.ndarray, x: np.ndarray, y: np.ndarray) -> np.ndarray:
    h, w = image.shape
    x0 = np.clip(np.floor(x).astype(np.int64), 0, w - 2)
    y0 = np.clip(np.floor(y).astype(np.int64), 0, h - 2)
    fx = np.clip(x - x0, 0.0, 1.0)
    fy = np.clip(y - y0, 0.0, 1.0)
    top = image[y0, x0] * (1 - fx) + image[y0, x0 + 1] * fx
    bottom = image[y0 + 1, x0] * (1 - fx) + image[y0 + 1, x0 + 1] * fx
    return top * (1 - fy) + bottom * fy


def tile_static_shares(static: np.ndarray, grid: TileGrid) -> np.ndarray:
    height, width = static.shape
    integral = np.zeros((height + 1, width + 1), dtype=np.float64)
    integral[1:, 1:] = static.astype(np.float64).cumsum(0).cumsum(1)
    x1, y1, x2, y2 = grid.x0, grid.y0, grid.x0 + TILE_SIZE, grid.y0 + TILE_SIZE
    return (integral[y2, x2] - integral[y1, x2] - integral[y2, x1] + integral[y1, x1]) / (TILE_SIZE * TILE_SIZE)


def measure_motion(current: np.ndarray, previous: np.ndarray, static: np.ndarray | None = None) -> TileMotion:
    """Per tile, where the current tile sits in the previous frame, and how far to trust it. Static tiles get no trust."""
    height, width = current.shape
    grid = make_tile_grid(width, height)
    levels = PYRAMID_LEVELS
    while levels > 0 and (width >> levels) < MIN_COARSE_WIDTH:
        levels -= 1
    excluded: np.ndarray | None = None
    if static is not None and static.shape == current.shape:
        cur_pyramid = [fill_static(current, static)]
        prev_pyramid = [fill_static(previous, static)]
        excluded = tile_static_shares(static, grid) >= STATIC_TILE_SHARE
    else:
        cur_pyramid = [current.astype(np.float32)]
        prev_pyramid = [previous.astype(np.float32)]
    for _ in range(levels):
        cur_pyramid.append(pyramid_down(cur_pyramid[-1]))
        prev_pyramid.append(pyramid_down(prev_pyramid[-1]))

    factor = 1 << levels
    coarse_cur, coarse_prev = cur_pyramid[levels], prev_pyramid[levels]
    block = BLOCK_PER_LEVEL[levels]
    half = block // 2
    cx = np.clip(grid.cx // factor, half, coarse_cur.shape[1] - 1 - (block - half - 1))
    cy = np.clip(grid.cy // factor, half, coarse_cur.shape[0] - 1 - (block - half - 1))
    radius = max(2, int(math.ceil(SEARCH_RADIUS_FRACTION * width / factor)))
    dx, dy = coarse_search(coarse_cur, coarse_prev, cx, cy, block, radius)

    best = np.zeros(dx.size)
    for level in range(levels - 1, -1, -1):
        scale = 1 << level
        dx, dy = dx * 2, dy * 2
        dx, dy, best = refine_level(cur_pyramid[level], prev_pyramid[level], grid.cx // scale, grid.cy // scale, dx, dy,
                                    grid, BLOCK_PER_LEVEL[level], 2 if level == 0 else 1)
    if levels == 0:
        dx, dy, best = refine_level(cur_pyramid[0], prev_pyramid[0], grid.cx, grid.cy, dx, dy, grid, BLOCK_PER_LEVEL[0], 2)

    cur, prev = cur_pyramid[0], prev_pyramid[0]
    # How clearly the best match beat a rival elsewhere.
    x, y = block_positions(grid.cx, grid.cy, BLOCK_PER_LEVEL[0], 2, width, height)
    reference = cur[y, x]
    reference = reference - reference.mean(1, keepdims=True)
    runner = np.full(dx.size, np.inf)
    for ring in RUNNER_UP_RINGS:
        for oy, ox in ((-ring, 0), (ring, 0), (0, -ring), (0, ring), (-ring, -ring), (-ring, ring), (ring, -ring), (ring, ring)):
            runner = np.minimum(runner, match_cost(reference, prev, x, y, dx + ox, dy + oy))
    finite_runner = np.isfinite(runner) & np.isfinite(best)
    distinct = np.zeros(dx.size, dtype=np.float64)
    distinct[finite_runner] = 1.0 - (best[finite_runner] + CONF_COST_FLOOR) / (runner[finite_runner] + CONF_COST_FLOOR)
    match_score = np.clip(distinct / CONF_DISTINCT_FULL, 0.0, 1.0)

    # Texture (the weaker axis of the structure tensor) and the sub-texel step, on the full block.
    grad_y, grad_x = np.gradient(cur)
    fx, fy = block_positions(grid.cx, grid.cy, BLOCK_PER_LEVEL[0], 1, width, height)
    gx, gy = grad_x[fy, fx], grad_y[fy, fx]
    full_block = cur[fy, fx]
    full_block = full_block - full_block.mean(1, keepdims=True)
    sxx, sxy, syy = (gx * gx).sum(1), (gx * gy).sum(1), (gy * gy).sum(1)
    trace = sxx + syy
    det = sxx * syy - sxy * sxy
    weakest = 0.5 * (trace - np.sqrt(np.maximum(trace * trace - 4.0 * det, 0.0))) / fx.shape[1]
    texture_score = weakest / (weakest + CONF_TEXTURE_HALF)

    start_x = dx.astype(np.float64)
    start_y = dy.astype(np.float64)
    mx, my = start_x.copy(), start_y.copy()
    solvable = det > 1e-6
    for _ in range(LK_ITERATIONS):
        warped = bilinear_sample(prev, fx + mx[:, None], fy + my[:, None])
        error = full_block - (warped - warped.mean(1, keepdims=True))
        bx, by = (gx * error).sum(1), (gy * error).sum(1)
        step_x = np.zeros(dx.size)
        step_y = np.zeros(dx.size)
        step_x[solvable] = (syy[solvable] * bx[solvable] - sxy[solvable] * by[solvable]) / det[solvable]
        step_y[solvable] = (sxx[solvable] * by[solvable] - sxy[solvable] * bx[solvable]) / det[solvable]
        mx += step_x
        my += step_y
    failed = (np.abs(mx - start_x) > LK_MAX_SHIFT) | (np.abs(my - start_y) > LK_MAX_SHIFT) | ~np.isfinite(mx) | ~np.isfinite(my)
    mx[failed], my[failed] = start_x[failed], start_y[failed]

    confidence = texture_score * match_score
    confidence[~np.isfinite(best)] = 0.0
    if excluded is not None:
        confidence[excluded] = 0.0
    return TileMotion(grid, mx, my, confidence)


# ---------------------------------------------------------------------------------------------------------------------
# The data a moving pair carries into the fits.
# ---------------------------------------------------------------------------------------------------------------------


@dataclass
class SolveResult:
    err: float
    base: float
    ratio: float
    inliers: np.ndarray
    inlier_share: float
    rotation_deg: float
    err_upper: float
    reverted: bool
    unguarded_err: float
    focal: float
    rotation: np.ndarray
    theta: np.ndarray
    depth_centre: float
    depth_spread: float


@dataclass
class PairLattice:
    """Everything the photometric audits need from one pair, sampled once so nothing is read twice."""
    burst: int
    pair: int
    frame: int
    width: int
    height: int
    px: np.ndarray
    py: np.ndarray
    cur: np.ndarray
    prev: np.ndarray
    target_ok: np.ndarray | None
    depth: np.ndarray | None = None
    rg: dict = field(default_factory=dict)
    timeline_cur: dict | None = None
    timeline_prev: dict | None = None
    block_moving: bool = False
    still: bool = False
    plain_error: float = 0.0
    tiles: Any = None
    rg_offset: dict = field(default_factory=dict)  # -1 or 1 -> resource -> samples from that neighbouring frame.


def photometric_image(luma: np.ndarray, static: np.ndarray | None) -> np.ndarray:
    """The luma the audits compare: static content filled in, then low-passed."""
    base = fill_static(luma, static) if static is not None and static.shape == luma.shape else luma.astype(np.float32)
    return (box_sum(base, PHOTO_BLUR_RADIUS) / box_sum(np.ones(base.shape), PHOTO_BLUR_RADIUS)).astype(np.float32)


def make_pair_lattice(burst: int, pair: int, frame: int, current: np.ndarray, previous: np.ndarray, static: np.ndarray | None) -> PairLattice:
    height, width = current.shape
    xs, ys = np.meshgrid(np.arange(PHOTO_STRIDE // 2, width, PHOTO_STRIDE), np.arange(PHOTO_STRIDE // 2, height, PHOTO_STRIDE))
    px, py = xs.ravel().astype(np.int64), ys.ravel().astype(np.int64)
    target_ok: np.ndarray | None = None
    if static is not None and static.shape == current.shape:
        keep = ~static[py, px]
        px, py = px[keep], py[keep]
        target_ok = ~static
    cur_image, prev_image = photometric_image(current, static), photometric_image(previous, static)
    difference = cur_image[py, px] - prev_image[py, px]
    plain_error = float(np.abs(difference - np.median(difference)).mean()) if difference.size else 0.0
    return PairLattice(burst, pair, frame, width, height, px, py, cur_image[py, px], prev_image, target_ok, plain_error=plain_error)


def photometric_noise_floor(lattices: list[PairLattice]) -> tuple[float, dict[str, Any]]:
    """What an unwarped error must exceed in this capture: the capture's own still pairs say how much a still picture changes."""
    still = [lattice.plain_error for lattice in lattices if lattice.still]
    measured = median_or(still, 0.0)
    floor = max(PHOTO_NOISE_FLOOR, PHOTO_NOISE_GAIN * measured)
    return floor, {"floor": floor, "still_pairs": len(still), "still_error_median": measured}


def sample_at_lattice(values: np.ndarray, lattice: PairLattice) -> np.ndarray:
    vh, vw = values.shape[:2]
    ix = np.clip(np.floor((lattice.px + 0.5) / lattice.width * vw).astype(np.int64), 0, vw - 1)
    iy = np.clip(np.floor((lattice.py + 0.5) / lattice.height * vh).astype(np.int64), 0, vh - 1)
    return values[iy, ix]


def warp_error(lattice: PairLattice, keep: np.ndarray | None, vx: np.ndarray, vy: np.ndarray) -> tuple[float, float] | None:
    """(warped error, unwarped error) in mean absolute luma levels, on the texels whose target is usable, or None."""
    x = lattice.px if keep is None else lattice.px[keep]
    y = lattice.py if keep is None else lattice.py[keep]
    current = lattice.cur if keep is None else lattice.cur[keep]
    tx, ty = x + vx, y + vy
    with np.errstate(invalid="ignore"):
        inside = (tx >= 0.0) & (tx <= lattice.width - 1) & (ty >= 0.0) & (ty <= lattice.height - 1)
    if lattice.target_ok is not None and inside.any():
        rows = np.flatnonzero(inside)
        reachable = lattice.target_ok[np.rint(ty[rows]).astype(np.int64), np.rint(tx[rows]).astype(np.int64)]
        inside[rows[~reachable]] = False
    count = int(inside.sum())
    if count < PHOTO_MIN_SAMPLES or count < PHOTO_MIN_INSIDE_SHARE * x.size:
        return None
    # The median offset takes out an exposure change between the two frames.
    warped = current[inside] - bilinear_sample(lattice.prev, tx[inside], ty[inside])
    plain = current[inside] - lattice.prev[y[inside], x[inside]]
    warped = warped - np.median(warped)
    plain = plain - np.median(plain)
    return float(np.abs(warped).mean()), float(np.abs(plain).mean())


@dataclass
class PairTiles:
    burst: int
    pair: int
    frame: int
    width: int
    height: int
    tx: np.ndarray
    ty: np.ndarray
    mx: np.ndarray
    my: np.ndarray
    depth: np.ndarray | None
    timeline_cur: dict | None
    timeline_prev: dict | None
    solve: SolveResult | None = None

    @property
    def depth_ok(self) -> np.ndarray:
        if self.depth is None:
            return np.zeros(self.mx.size, dtype=bool)
        return np.isfinite(self.depth)


def tile_depth_samples(depth: np.ndarray, grid: TileGrid, width: int, height: int) -> np.ndarray:
    """Each tile's raw depth: the median of a small lattice over its footprint. NaN if nothing there is finite."""
    dh, dw = depth.shape
    fractions = (np.arange(DEPTH_TILE_SAMPLES) + 0.5) / DEPTH_TILE_SAMPLES
    gy, gx = np.meshgrid(fractions, fractions, indexing="ij")
    px = (grid.x0[:, None] + TILE_SIZE * gx.ravel()[None, :]) / width * dw
    py = (grid.y0[:, None] + TILE_SIZE * gy.ravel()[None, :]) / height * dh
    ix = np.clip(np.floor(px).astype(np.int64), 0, dw - 1)
    iy = np.clip(np.floor(py).astype(np.int64), 0, dh - 1)
    samples = depth[iy, ix].astype(np.float64)
    samples[~np.isfinite(samples)] = np.inf
    samples.sort(axis=1)
    finite = np.sum(np.isfinite(samples), axis=1)
    out = np.full(samples.shape[0], np.nan)
    has = finite > 0
    out[has] = samples[has, (finite[has] - 1) // 2]
    return out


def tile_centre_samples(values: np.ndarray, grid: TileGrid, width: int, height: int) -> np.ndarray:
    vh, vw = values.shape[:2]
    ix = np.clip(np.floor(grid.cx / width * vw).astype(np.int64), 0, vw - 1)
    iy = np.clip(np.floor(grid.cy / height * vh).astype(np.int64), 0, vh - 1)
    return values[iy, ix]


# ---------------------------------------------------------------------------------------------------------------------
# Velocity candidates.
# ---------------------------------------------------------------------------------------------------------------------


@dataclass
class VelocityAccumulator:
    resource: int
    dump_w: int = 0
    dump_h: int = 0
    src_w: int = 0
    src_h: int = 0
    src_format: int = 0
    luma_w: int = 0
    luma_h: int = 0
    dumps: int = 0
    texels: int = 0
    non_finite_texels: int = 0
    exact: Counter = field(default_factory=Counter)
    tiles: list = field(default_factory=list)  # (pair index, mx, my, vx, vy), confident tiles only.


def count_exact_values(rg: np.ndarray, counter: Counter) -> tuple[int, int]:
    """Adds the most common exact (R, G) pairs of one dump. Returns (texels, finite texels)."""
    values = rg.reshape(-1, 2)
    finite = np.isfinite(values).all(1)
    clean = values[finite] + 0.0  # Folds -0.0 into 0.0.
    if clean.size:
        bits = clean.astype("<f4").view("<u4")
        keys = (bits[:, 0].astype(np.uint64) << np.uint64(32)) | bits[:, 1].astype(np.uint64)
        unique, counts = np.unique(keys, return_counts=True)
        for position in np.lexsort((unique, -counts))[:8]:
            counter[int(unique[position])] += int(counts[position])
    return int(values.shape[0]), int(finite.sum())


def decode_exact_key(key: int) -> tuple[float, float]:
    r = struct.unpack("<f", struct.pack("<I", (key >> 32) & 0xFFFFFFFF))[0]
    g = struct.unpack("<f", struct.pack("<I", key & 0xFFFFFFFF))[0]
    return r, g


def robust_line(measured: np.ndarray, value: np.ndarray, rng: np.random.Generator) -> tuple[float, float] | None:
    """measured = a * value + b: seeded two-point hypotheses scored by median residual, then Tukey IRLS."""
    count = measured.size
    first = rng.integers(0, count, LINE_HYPOTHESES)
    second = rng.integers(0, count, LINE_HYPOTHESES)
    gap = value[first] - value[second]
    spread = float(np.ptp(value))
    usable = np.abs(gap) > max(spread * 1e-6, 1e-15)
    if not usable.any():
        return None
    slope = (measured[first] - measured[second])[usable] / gap[usable]
    offset = measured[first][usable] - slope * value[first][usable]
    picks = subsample(count, 4000)
    residuals = np.abs(measured[picks][None, :] - (slope[:, None] * value[picks][None, :] + offset[:, None]))
    scores = np.median(residuals, axis=1)
    if not np.isfinite(scores).any():
        return None
    best = int(np.nanargmin(scores))
    a, b = float(slope[best]), float(offset[best])
    for _ in range(8):
        residual = measured - (a * value + b)
        scale = max(1.4826 * float(np.median(np.abs(residual))), 1e-3)
        u = residual / (4.685 * scale)
        weight = (1.0 - u * u) ** 2 * (np.abs(u) < 1.0)
        total = float(weight.sum())
        if total < 2.0:
            break
        mean_v = float((weight * value).sum()) / total
        mean_m = float((weight * measured).sum()) / total
        denominator = float((weight * (value - mean_v) ** 2).sum())
        if denominator <= 0.0:
            break
        a = float((weight * (value - mean_v) * (measured - mean_m)).sum()) / denominator
        b = mean_m - a * mean_v
    return a, b


def robust_slope(measured: np.ndarray, basis: np.ndarray) -> float | None:
    """measured = a * basis, through the origin."""
    usable = np.abs(basis) > 1e-12
    if int(usable.sum()) < 8:
        return None
    a = float(np.median(measured[usable] / basis[usable]))
    for _ in range(3):
        residual = measured - a * basis
        scale = max(1.4826 * float(np.median(np.abs(residual))), 1e-3)
        weight = 1.0 / (1.0 + (residual / (2.385 * scale)) ** 2)
        denominator = float((weight * basis * basis).sum())
        if denominator <= 0.0:
            break
        a = float((weight * basis * measured).sum()) / denominator
    return a if math.isfinite(a) else None


@dataclass
class AxisFit:
    linear_a: float
    linear_b: float
    linear_mar: float
    power_a: float
    power_p: float
    power_c: float
    power_mar: float
    use_power: bool = False

    @property
    def gain(self) -> float:
        return self.power_mar / self.linear_mar if self.linear_mar > 0.0 else 1.0

    @property
    def wants_power(self) -> bool:
        return self.power_p != 1.0 and self.gain <= POWER_GAIN_MAX

    def predict(self, value: np.ndarray) -> np.ndarray:
        if self.use_power:
            return self.power_a * signed_power(value - self.power_c, self.power_p)
        return self.linear_a * value + self.linear_b


def fit_power(measured: np.ndarray, value: np.ndarray, a: float, b: float) -> tuple[float, float, float] | None:
    """Best (power, bias, scale) for measured = scale * sign(v - bias) * |v - bias|^power."""
    picks = subsample(measured.size, 3000)
    ms, vs = measured[picks], value[picks]
    low, high = (float(x) for x in np.percentile(vs, [2.0, 98.0]))
    span = max(high - low, 1e-9)
    grid = [float(x) for x in np.linspace(low, high, 33)]
    grid += [c for c in POWER_BIAS_CANDIDATES if low - span * 0.5 <= c <= high + span * 0.5]
    if a != 0.0 and math.isfinite(-b / a) and low - span <= -b / a <= high + span:
        grid.append(-b / a)
    best: tuple[float, float, float, float] | None = None

    def consider(power: float, bias: float) -> None:
        nonlocal best
        basis = signed_power(vs - bias, power)
        slope = robust_slope(ms, basis)
        if slope is None:
            return
        score = float(np.median(np.abs(ms - slope * basis)))
        if math.isfinite(score) and (best is None or score < best[0] - 1e-12):
            best = (score, power, bias, slope)

    for power in POWER_GRID:
        for bias in grid:
            consider(power, bias)
    if best is None:
        return None
    step = span / 32.0
    centre = best[2]
    for bias in np.linspace(centre - step, centre + step, 21):
        consider(best[1], float(bias))
    _, power, bias, slope = best
    full = signed_power(value - bias, power)
    refined = robust_slope(measured, full)
    return power, bias, slope if refined is None else refined


def fit_axis(measured: np.ndarray, value: np.ndarray, rng: np.random.Generator) -> AxisFit | None:
    if measured.size < MIN_USABLE_TILES or float(np.ptp(value)) <= 0.0:
        return None
    line = robust_line(measured, value, rng)
    if line is None:
        return None
    a, b = line
    linear_mar = float(np.median(np.abs(measured - (a * value + b))))
    power = fit_power(measured, value, a, b)
    if power is None:
        return AxisFit(a, b, linear_mar, a, 1.0, -b / a if a else 0.0, linear_mar)
    p, c, slope = power
    power_mar = float(np.median(np.abs(measured - slope * signed_power(value - c, p))))
    return AxisFit(a, b, linear_mar, slope, p, c, power_mar)


def fit_velocity(mx: np.ndarray, my: np.ndarray, vx: np.ndarray, vy: np.ndarray) -> tuple[AxisFit, AxisFit] | None:
    rng = np.random.default_rng(FIT_SEED)
    x_fit = fit_axis(mx, vx, rng)
    y_fit = fit_axis(my, vy, rng)
    if x_fit is None or y_fit is None:
        return None
    # An encoding applies to both channels, so both must want the power term.
    x_fit.use_power = y_fit.use_power = x_fit.wants_power and y_fit.wants_power
    return x_fit, y_fit


def axis_report(fit: AxisFit, dump_side: int, source_side: int) -> dict[str, Any]:
    a = fit.power_a if fit.use_power else fit.linear_a
    bias: float | None
    if fit.use_power:
        bias = fit.power_c
    elif fit.linear_a != 0.0:
        bias = -fit.linear_b / fit.linear_a
    else:
        bias = None
    return {
        "scale": a,
        "sign": 1 if a >= 0.0 else -1,
        "offset": 0.0 if fit.use_power else fit.linear_b,
        "bias": bias,
        "power": fit.power_p if fit.use_power else 1.0,
        "scale_uv": a / dump_side,
        "scale_texture_pixels": a * source_side / dump_side,
        "power_fit_gain": fit.gain,
        "power_fit_exponent": fit.power_p,
    }


def classify_units(ratio: float, aspect: float) -> str:
    near_one = abs(ratio - 1.0) <= UNITS_TOLERANCE
    near_aspect = abs(ratio - aspect) <= UNITS_TOLERANCE * aspect
    if near_one and near_aspect:
        return "ambiguous"
    if near_aspect:
        return "uv"
    return "pixels" if near_one else "other"


def r_squared(measured: np.ndarray, predicted: np.ndarray) -> float:
    if measured.size < 2:
        return 0.0
    total = float(((measured - measured.mean()) ** 2).sum())
    if total <= 0.0:
        return 0.0
    return 1.0 - float(((measured - predicted) ** 2).sum()) / total


def analyze_velocity_candidate(acc: VelocityAccumulator, moving_pairs: int) -> tuple[dict[str, Any], tuple[AxisFit, AxisFit] | None]:
    """The regression against block-matched motion. Photometric evidence decides later; these numbers stay in the report."""
    report: dict[str, Any] = {
        "resource": acc.resource, "dump_w": acc.dump_w, "dump_h": acc.dump_h, "src_w": acc.src_w, "src_h": acc.src_h,
        "src_format": acc.src_format, "dumps_used": acc.dumps, "pairs_used": 0, "tiles_used": 0, "tiles_excluded_marker": 0,
        "non_finite_texel_share": share(acc.non_finite_texels, acc.texels), "status": "no_fit", "encoding": None, "units": None,
        "x": None, "y": None, "scale_ratio_xy": None, "aspect": share(acc.luma_w, acc.luma_h), "markers": [], "marker_share": 0.0,
        "r2_inliers": None, "r2_all": None, "inlier_share": None, "error_median_texels": None, "baseline_median_texels": None,
        "baseline_ratio": None, "pair_pass_share": None, "passed": False, "reasons": [],
    }
    if not acc.tiles:
        report["reasons"].append("no confident tiles on moving pairs")
        return report, None
    pair_ids = np.concatenate([np.full(t[1].size, t[0]) for t in acc.tiles])
    mx = np.concatenate([t[1] for t in acc.tiles]).astype(np.float64)
    my = np.concatenate([t[2] for t in acc.tiles]).astype(np.float64)
    vx32 = np.concatenate([t[3] for t in acc.tiles])
    vy32 = np.concatenate([t[4] for t in acc.tiles])
    finite = np.isfinite(vx32) & np.isfinite(vy32)
    pair_ids, mx, my, vx32, vy32 = pair_ids[finite], mx[finite], my[finite], vx32[finite], vy32[finite]
    vx, vy = vx32.astype(np.float64), vy32.astype(np.float64)
    scale = texel_scale(acc.luma_w)

    ordered = sorted(acc.exact.items(), key=lambda kv: (-kv[1], kv[0]))
    if ordered and acc.texels and ordered[0][1] >= 0.999 * acc.texels:
        report["status"] = "constant"
        report["reasons"].append("the texture holds one value")
        return report, None
    candidates = [(key, count) for key, count in ordered if count >= MARKER_MIN_SHARE * acc.texels][:MARKER_MAX_CANDIDATES]
    decoded = [decode_exact_key(key) for key, _ in candidates]
    masks = [(vx32 == r) & (vy32 == g) for r, g in decoded]
    any_candidate = np.zeros(mx.size, dtype=bool)
    for mask in masks:
        any_candidate |= mask

    rest = ~any_candidate
    fit = fit_velocity(mx[rest], my[rest], vx[rest], vy[rest]) if int(rest.sum()) >= MIN_USABLE_TILES else None
    if fit is None:
        report["tiles_excluded_marker"] = int(any_candidate.sum())
        report["reasons"].append("too few tiles outside exact-value candidates, or no spread in the values")
        return report, None
    markers: list[dict[str, Any]] = []
    excluded = np.zeros(mx.size, dtype=bool)
    for (key, count), (r, g), mask in zip(candidates, decoded, masks):
        if not mask.any():
            continue
        px = fit[0].predict(np.array([r], dtype=np.float64))[0]
        py = fit[1].predict(np.array([g], dtype=np.float64))[0]
        motion = np.hypot(mx[mask], my[mask])
        follows = np.hypot(mx[mask] - px, my[mask] - py) <= inlier_tolerance(motion, scale)
        follow_share = float(follows.mean())
        if follow_share < MARKER_MAX_FOLLOW_SHARE:
            markers.append({"value": [r, g], "share": share(count, acc.texels), "follow_share": follow_share})
            excluded |= mask
    used = ~excluded
    if excluded.any() or any_candidate.any():
        fit = fit_velocity(mx[used], my[used], vx[used], vy[used]) if int(used.sum()) >= MIN_USABLE_TILES else None
        if fit is None:
            report["tiles_excluded_marker"] = int(excluded.sum())
            report["markers"] = markers
            report["marker_share"] = sum(m["share"] for m in markers)
            report["reasons"].append("too few tiles outside the markers, or no spread in the values")
            return report, None

    x_fit, y_fit = fit
    mx_u, my_u, vx_u, vy_u, ids_u = mx[used], my[used], vx[used], vy[used], pair_ids[used]
    px, py = x_fit.predict(vx_u), y_fit.predict(vy_u)
    residual = np.hypot(mx_u - px, my_u - py)
    motion = np.hypot(mx_u, my_u)
    inlier = residual <= inlier_tolerance(motion, scale)
    measured_all = np.concatenate([mx_u, my_u])
    predicted_all = np.concatenate([px, py])
    both_inlier = np.concatenate([inlier, inlier])
    err, base = float(np.median(residual)), float(np.median(motion))
    pair_results = []
    for pid in np.unique(ids_u):
        selected = ids_u == pid
        if int(selected.sum()) < PAIR_MIN_TILES:
            continue
        pair_err, pair_base = float(np.median(residual[selected])), float(np.median(motion[selected]))
        pair_results.append(pair_err <= BASELINE_RATIO_MAX * pair_base)

    ratio_value = abs(x_fit.power_a if x_fit.use_power else x_fit.linear_a) / max(abs(y_fit.power_a if y_fit.use_power else y_fit.linear_a), 1e-30)
    aspect = report["aspect"]
    report.update({
        "pairs_used": len(pair_results),
        "tiles_used": int(used.sum()),
        "tiles_excluded_marker": int(excluded.sum()),
        "encoding": "power" if x_fit.use_power else "linear",
        "units": classify_units(ratio_value, aspect) if aspect > 0.0 else None,
        "x": axis_report(x_fit, acc.luma_w, acc.src_w),
        "y": axis_report(y_fit, acc.luma_h, acc.src_h),
        "scale_ratio_xy": ratio_value,
        "markers": markers,
        "marker_share": sum(m["share"] for m in markers),
        "r2_inliers": r_squared(measured_all[both_inlier], predicted_all[both_inlier]),
        "r2_all": r_squared(measured_all, predicted_all),
        "inlier_share": float(inlier.mean()),
        "error_median_texels": err,
        "baseline_median_texels": base,
        "baseline_ratio": share(err, base),
        "pair_pass_share": share(sum(pair_results), len(pair_results)),
    })
    reasons = report["reasons"]
    needed_pairs = VELOCITY_MARKER_MIN_PAIRS if markers else MIN_MOVING_FRAMES
    if len(pair_results) < needed_pairs:
        reasons.append(f"{len(pair_results)} usable pairs, needs {needed_pairs}")
    if int(used.sum()) < MIN_USABLE_TILES:
        reasons.append(f"{int(used.sum())} usable tiles, needs {MIN_USABLE_TILES}")
    if report["r2_inliers"] < VELOCITY_R2_MIN:
        reasons.append(f"R-squared {report['r2_inliers']:.3f} below {VELOCITY_R2_MIN}")
    if report["inlier_share"] < VELOCITY_INLIER_SHARE_MIN:
        reasons.append(f"inlier share {report['inlier_share']:.3f} below {VELOCITY_INLIER_SHARE_MIN}")
    if report["baseline_ratio"] > BASELINE_RATIO_MAX or base <= 0.0:
        reasons.append(f"error is {report['baseline_ratio']:.3f} of the no-motion baseline, limit {BASELINE_RATIO_MAX}")
    if err > FIT_ERROR_MAX_TEXELS * scale:
        reasons.append(f"median error {err:.2f} texels above {FIT_ERROR_MAX_TEXELS * scale:.2f}")
    if report["pair_pass_share"] < PAIR_PASS_SHARE_MIN:
        reasons.append(f"only {report['pair_pass_share']:.2f} of pairs beat the baseline, needs {PAIR_PASS_SHARE_MIN}")
    report["passed"] = not reasons
    report["status"] = "pass" if report["passed"] else "reject"
    report["moving_pairs"] = moving_pairs
    return report, fit


# ---------------------------------------------------------------------------------------------------------------------
# The photometric audit of a velocity candidate: it needs no block matching, so it survives motion blur.
# ---------------------------------------------------------------------------------------------------------------------

UNORM_RG_FORMATS = frozenset({35, 49})  # R16G16_UNORM, R8G8_UNORM: stored 0..1, so a signed vector needs a bias.


@dataclass(frozen=True)
class Hypothesis:
    decode: str  # raw, bias (0.5 removed) or regression (the fit's own decoding).
    units: str   # uv, ndc, pixels, or regression.
    sign_x: int
    sign_y: int

    @property
    def label(self) -> str:
        return f"{self.decode}/{self.units}/x{'+' if self.sign_x > 0 else '-'}/y{'+' if self.sign_y > 0 else '-'}"


def build_hypotheses(src_format: int, has_regression: bool) -> list[Hypothesis]:
    out: list[Hypothesis] = []
    for decode in ("raw", "bias") if src_format in UNORM_RG_FORMATS else ("raw",):
        for units in ("uv", "ndc", "pixels"):
            for sign_y in (1, -1):
                for sign_x in (1, -1):
                    out.append(Hypothesis(decode, units, sign_x, sign_y))
    if has_regression:
        out.append(Hypothesis("regression", "regression", 1, 1))
    return out


def decode_vectors(hypothesis: Hypothesis, r: np.ndarray, g: np.ndarray, acc: VelocityAccumulator, lattice: PairLattice,
                   regression: tuple[AxisFit, AxisFit] | None, scale: float = 1.0) -> tuple[np.ndarray, np.ndarray]:
    """Motion in luma texels, current to previous, if this hypothesis is how the texture is encoded."""
    if hypothesis.decode == "regression" and regression is not None:
        return regression[0].predict(r) * scale, regression[1].predict(g) * scale
    if hypothesis.decode == "bias":
        r, g = r - 0.5, g - 0.5
    if hypothesis.units == "uv":
        unit_x, unit_y = float(lattice.width), float(lattice.height)
    elif hypothesis.units == "ndc":
        unit_x, unit_y = lattice.width * 0.5, lattice.height * 0.5
    else:
        unit_x, unit_y = lattice.width / max(acc.src_w, 1), lattice.height / max(acc.src_h, 1)
    return hypothesis.sign_x * unit_x * scale * r, hypothesis.sign_y * unit_y * scale * g


def lattice_exact_values(rg: np.ndarray) -> tuple[np.ndarray, np.ndarray, list[tuple[int, float, float, int, np.ndarray]]]:
    """Finite mask, mask of exact-value candidates, and those candidates, for one dump's lattice samples."""
    finite = np.isfinite(rg).all(1)
    any_exact = np.zeros(rg.shape[0], dtype=bool)
    exact: list[tuple[int, float, float, int, np.ndarray]] = []
    clean = rg[finite] + 0.0  # Folds -0.0 into 0.0.
    if not clean.size:
        return finite, any_exact, exact
    bits = clean.astype("<f4").view("<u4")
    keys = (bits[:, 0].astype(np.uint64) << np.uint64(32)) | bits[:, 1].astype(np.uint64)
    unique, counts = np.unique(keys, return_counts=True)
    for position in np.lexsort((unique, -counts))[:MARKER_MAX_CANDIDATES]:
        if counts[position] < MARKER_MIN_SHARE * clean.shape[0]:
            break
        key = int(unique[position])
        r, g = decode_exact_key(key)
        mask = (rg[:, 0] == r) & (rg[:, 1] == g)
        any_exact |= mask
        exact.append((key, r, g, int(counts[position]), mask))
    return finite, any_exact, exact


@dataclass
class PhotoPair:
    lattice: PairLattice
    keep: np.ndarray
    r: np.ndarray
    g: np.ndarray
    finite_count: int
    exact: list
    outcomes: dict  # Hypothesis index -> (ratio, claimed motion, unwarped error).


def frame_pairing_probe(hypothesis: Hypothesis, index: int, resource: int, records: list[PhotoPair], acc: VelocityAccumulator,
                        regression: tuple[AxisFit, AxisFit] | None) -> dict[str, Any]:
    """Tries the winner with this texture from one frame earlier and one frame later: if the dumps were off by one, a neighbour wins."""
    out: dict[str, Any] = {}
    suspected = False
    for offset, name in ((-1, "texture_one_frame_earlier"), (1, "texture_one_frame_later")):
        aligned: list[float] = []
        shifted: list[float] = []
        better = 0
        for record in records:
            other = record.lattice.rg_offset.get(offset, {}).get(resource)
            if other is None:
                continue
            keep = record.keep & np.isfinite(other).all(1)
            vx, vy = decode_vectors(hypothesis, other[keep, 0].astype(np.float64), other[keep, 1].astype(np.float64), acc, record.lattice, regression)
            outcome = warp_error(record.lattice, keep, vx, vy)
            if outcome is None or outcome[1] <= 0.0:
                continue
            ratio = outcome[0] / outcome[1]
            aligned.append(record.outcomes[index][0])
            shifted.append(ratio)
            if ratio * PHOTO_TIE_MARGIN < record.outcomes[index][0]:
                better += 1
        out[name] = {"pairs": len(shifted), "ratio_median": median_or(shifted, 0.0) if shifted else None, "aligned_ratio_median": median_or(aligned, 0.0) if aligned else None, "pairs_better_than_aligned": better}
        if shifted and better >= 0.5 * len(shifted) and median_or(shifted) * PHOTO_TIE_MARGIN < median_or(aligned):
            suspected = True
    out["off_by_one_suspected"] = suspected
    return out


def confirm_winner(hypothesis: Hypothesis, index: int, records: list[PhotoPair], acc: VelocityAccumulator,
                   regression: tuple[AxisFit, AxisFit] | None) -> tuple[int, int, list[dict[str, Any]]]:
    """Whether the winner's scale is the right one, and which exact values are "no data" markers."""
    scale_ok = 0
    tally: dict[int, dict[str, Any]] = {}
    lattice_total = 0
    for record in records:
        lattice = record.lattice
        ratio = record.outcomes[index][0]
        lattice_total += record.finite_count
        best_probe = math.inf
        for probe in PHOTO_SCALE_PROBES:
            vx, vy = decode_vectors(hypothesis, record.r, record.g, acc, lattice, regression, probe)
            outcome = warp_error(lattice, record.keep, vx, vy)
            if outcome is not None and outcome[1] > 0.0:
                best_probe = min(best_probe, outcome[0] / outcome[1])
        if ratio <= best_probe * PHOTO_SCALE_TOLERANCE:
            scale_ok += 1
        for key, r, g, count, mask in record.exact:
            entry = tally.setdefault(key, {"value": [r, g], "count": 0, "tests": 0, "follows": 0})
            entry["count"] += count
            size = int(mask.sum())
            vx0, vy0 = decode_vectors(hypothesis, np.array([r], dtype=np.float64), np.array([g], dtype=np.float64), acc, lattice, regression)
            says_still = math.hypot(float(vx0[0]), float(vy0[0])) < PHOTO_MIN_CLAIM_TEXELS * texel_scale(lattice.width)
            vx, vy = (np.zeros(size), np.zeros(size)) if says_still else (np.full(size, float(vx0[0])), np.full(size, float(vy0[0])))
            outcome = warp_error(lattice, mask, vx, vy)
            if says_still:
                # "No motion" is true only if these texels really are not changing while the rest of the picture is.
                if outcome is None:
                    continue
                entry["tests"] += 1
                entry["follows"] += 1 if outcome[1] <= 0.5 * record.outcomes[index][2] else 0
            else:
                entry["tests"] += 1
                entry["follows"] += 1 if outcome is not None and outcome[1] > 0.0 and outcome[0] / outcome[1] <= PHOTO_PAIR_RATIO_MAX else 0
    markers: list[dict[str, Any]] = []
    for key in sorted(tally):
        entry = tally[key]
        share_value = share(entry["count"], lattice_total)
        follow_share = share(entry["follows"], entry["tests"])
        if entry["tests"] > 0 and share_value >= MARKER_MIN_SHARE and follow_share < MARKER_MAX_FOLLOW_SHARE:
            markers.append({"value": entry["value"], "share": share_value, "follow_share": follow_share})
    markers.sort(key=lambda m: -m["share"])
    return scale_ok, len(records), markers


def pair_row(record: PhotoPair, index: int, hypotheses: list[Hypothesis], noise_floor: float, won_keys: set[tuple[int, int]]) -> dict[str, Any]:
    """One counted pair of a winner: its numbers, and which hypothesis did best on that pair alone."""
    ratio, claim, unwarped = record.outcomes[index]
    audible = {i: o for i, o in record.outcomes.items() if o[2] >= noise_floor}
    best_index = min(audible, key=lambda i: (audible[i][0], i))
    key = (record.lattice.burst, record.lattice.pair)
    return {"burst": key[0], "pair": key[1], "ratio": ratio, "unwarped_error": unwarped, "claim_texels": claim, "won": key in won_keys,
            "share_excluded_exact": share(int(record.finite_count - record.keep.sum()), record.finite_count),
            "best_hypothesis": hypotheses[best_index].label, "best_ratio": audible[best_index][0]}


def photometric_audit(resource: int, acc: VelocityAccumulator, regression: tuple[AxisFit, AxisFit] | None, lattices: list[PairLattice],
                      noise_floor: float) -> dict[str, Any]:
    hypotheses = build_hypotheses(acc.src_format, regression is not None)
    records: list[PhotoPair] = []
    mostly_still = 0
    for lattice in lattices:
        rg = lattice.rg.get(resource)
        if rg is None:
            continue
        finite, any_exact, exact = lattice_exact_values(rg)
        keep = finite & ~any_exact
        if int(keep.sum()) < PHOTO_MIN_SAMPLES:
            continue
        exact_count = int((finite & any_exact).sum())
        if exact_count >= PHOTO_EXACT_STILL_SHARE * int(finite.sum()):
            quiet = warp_error(lattice, finite & any_exact, np.zeros(exact_count), np.zeros(exact_count))
            if quiet is None or quiet[1] < noise_floor:
                mostly_still += 1
                continue
        r, g = rg[keep, 0].astype(np.float64), rg[keep, 1].astype(np.float64)
        minimum_claim = PHOTO_MIN_CLAIM_TEXELS * texel_scale(lattice.width)
        outcomes: dict[int, tuple[float, float, float]] = {}
        for index, hypothesis in enumerate(hypotheses):
            vx, vy = decode_vectors(hypothesis, r, g, acc, lattice, regression)
            claim = float(np.median(np.hypot(vx, vy)))
            if not math.isfinite(claim) or claim < minimum_claim:
                continue
            outcome = warp_error(lattice, keep, vx, vy)
            if outcome is not None and outcome[1] > 0.0:
                outcomes[index] = (outcome[0] / outcome[1], claim, outcome[1])
        records.append(PhotoPair(lattice, keep, r, g, int(finite.sum()), exact, outcomes))

    summaries: list[dict[str, Any]] = []
    for index, hypothesis in enumerate(hypotheses):
        counted: list[PhotoPair] = []
        won: list[PhotoPair] = []
        for record in records:
            outcome = record.outcomes.get(index)
            if outcome is None or outcome[2] < noise_floor:
                continue
            counted.append(record)
            best = min(o[0] for o in record.outcomes.values() if o[2] >= noise_floor)
            if outcome[0] <= PHOTO_PAIR_RATIO_MAX and outcome[0] <= best * PHOTO_TIE_MARGIN:
                won.append(record)
        summaries.append({"index": index, "hypothesis": hypothesis, "counted": counted, "won": won,
                          "ratio_median": median_or([r.outcomes[index][0] for r in counted], math.inf)})
    summaries.sort(key=lambda s: (-len(s["won"]), s["ratio_median"], s["index"]))
    report: dict[str, Any] = {"status": "no_pairs", "winner": None, "y_sign": None, "frame_pairing": None, "pairs_audited": len(records), "pairs_mostly_still": mostly_still, "pairs_counted": 0, "pairs_won": 0,
                              "win_share": None, "ratio_median": None, "undetermined": [], "scale_probe": None, "markers": [],
                              "ratio_per_pair": [], "runners_up": [], "passed": False, "reasons": [], "_won_pairs": []}
    active = [s for s in summaries if s["counted"]]
    if not active:
        report["reasons"].append("no pair where the texture claims motion and the image changed above noise")
        return report
    top = active[0]
    if top["hypothesis"].decode == "regression":
        # A named encoding says more than a fitted one, so it takes a tie.
        named = next((s for s in active if s["hypothesis"].decode != "regression" and len(s["won"]) == len(top["won"])
                      and s["ratio_median"] <= top["ratio_median"] * PHOTO_TIE_MARGIN), None)
        if named is not None:
            top = named
    report["runners_up"] = [{"label": s["hypothesis"].label, "pairs_counted": len(s["counted"]), "pairs_won": len(s["won"]), "ratio_median": s["ratio_median"]}
                            for s in [s for s in active if s is not top][:4]]
    if not top["won"]:
        report["status"] = "reject"
        report["pairs_counted"] = len(top["counted"])
        report["ratio_median"] = top["ratio_median"]
        report["win_share"] = 0.0
        report["reasons"].append(f"no hypothesis predicted the image on any pair (best median ratio {top['ratio_median']:.3f})")
        return report
    hypothesis, index, counted, won = top["hypothesis"], top["index"], top["counted"], top["won"]
    won_keys = {(r.lattice.burst, r.lattice.pair) for r in won}
    scale_ok, scale_tested, markers = confirm_winner(hypothesis, index, counted, acc, regression)
    win_share = share(len(won), len(counted))
    undetermined = []
    for axis, flip_x, flip_y in (("sign_x", -1, 1), ("sign_y", 1, -1)):
        twin = next((s for s in active if s["hypothesis"].decode == hypothesis.decode and s["hypothesis"].units == hypothesis.units
                     and s["hypothesis"].sign_x == hypothesis.sign_x * flip_x and s["hypothesis"].sign_y == hypothesis.sign_y * flip_y), None)
        if twin is not None and len(twin["won"]) == len(won) and twin["ratio_median"] <= top["ratio_median"] * PHOTO_TIE_MARGIN:
            undetermined.append(axis)
    # Does the vertical sign hold across pairs? Each pair votes only when one sign clearly beats the other.
    y_votes: Counter = Counter()
    flipped = next((i for i, h in enumerate(hypotheses) if h.decode == hypothesis.decode and h.units == hypothesis.units and h.sign_x == hypothesis.sign_x and h.sign_y == -hypothesis.sign_y), None)
    for record in counted:
        other = record.outcomes.get(flipped) if flipped is not None else None
        if other is None:
            y_votes["undecided"] += 1
        elif record.outcomes[index][0] * PHOTO_TIE_MARGIN < other[0]:
            y_votes["y_plus" if hypothesis.sign_y > 0 else "y_minus"] += 1
        elif other[0] * PHOTO_TIE_MARGIN < record.outcomes[index][0]:
            y_votes["y_minus" if hypothesis.sign_y > 0 else "y_plus"] += 1
        else:
            y_votes["undecided"] += 1
    y_sign = {"y_plus_pairs": y_votes["y_plus"], "y_minus_pairs": y_votes["y_minus"], "undecided_pairs": y_votes["undecided"],
              "flips_between_pairs": y_votes["y_plus"] > 0 and y_votes["y_minus"] > 0}
    report["y_sign"] = y_sign
    report["frame_pairing"] = frame_pairing_probe(hypothesis, index, resource, counted, acc, regression)
    needed = VELOCITY_MARKER_MIN_PAIRS if markers else MIN_MOVING_FRAMES
    reasons: list[str] = []
    if len(counted) < needed:
        reasons.append(f"{len(counted)} pairs counted, needs {needed}")
    if win_share < PHOTO_WIN_SHARE_MIN:
        reasons.append(f"won {win_share:.2f} of its pairs, needs {PHOTO_WIN_SHARE_MIN}")
    if top["ratio_median"] > PHOTO_PAIR_RATIO_MAX:
        reasons.append(f"median photometric ratio {top['ratio_median']:.3f} above {PHOTO_PAIR_RATIO_MAX}")
    if share(scale_ok, scale_tested) < PHOTO_SCALE_OK_SHARE:
        reasons.append(f"its scale is the best fit on only {scale_ok} of {scale_tested} pairs")
    report.update({
        "status": "pass" if not reasons else "reject",
        "winner": {"label": hypothesis.label, "decode": hypothesis.decode, "units": hypothesis.units, "sign_x": hypothesis.sign_x, "sign_y": hypothesis.sign_y},
        "pairs_counted": len(counted), "pairs_won": len(won), "win_share": win_share, "ratio_median": top["ratio_median"], "undetermined": undetermined,
        "scale_probe": {"ok_pairs": scale_ok, "tested_pairs": scale_tested}, "markers": markers, "passed": not reasons, "reasons": reasons,
        "ratio_per_pair": [pair_row(r, index, hypotheses, noise_floor, won_keys) for r in counted],
        "_won_pairs": sorted(won_keys),
    })
    return report


def merge_photometric(candidate: dict[str, Any], photometric: dict[str, Any]) -> None:
    """The photometric audit decides. The regression's verdict stays beside it."""
    candidate["regression_status"] = candidate["status"]
    candidate["regression_passed"] = candidate["passed"]
    candidate["regression_reasons"] = candidate["reasons"]
    if photometric["winner"] is not None:
        candidate["markers"] = photometric["markers"]
        candidate["marker_share"] = sum(m["share"] for m in photometric["markers"])
    candidate["_won_pairs"] = photometric.pop("_won_pairs")
    candidate["photometric"] = photometric
    candidate["passed"] = bool(photometric["passed"])
    candidate["reasons"] = list(photometric["reasons"])
    if candidate["passed"]:
        candidate["status"] = "pass"
    elif photometric["status"] != "no_pairs" or candidate["status"] not in ("no_fit", "constant"):
        candidate["status"] = "reject"


# ---------------------------------------------------------------------------------------------------------------------
# The camera solve (design: "Solve the camera when no matrix fits").
# ---------------------------------------------------------------------------------------------------------------------


def focal_from_hfov(width: int, hfov_deg: float) -> float:
    return 0.5 * width / math.tan(math.radians(hfov_deg) * 0.5)


def skew_matrix(v: np.ndarray) -> np.ndarray:
    return np.array([[0.0, -v[2], v[1]], [v[2], 0.0, -v[0]], [-v[1], v[0], 0.0]])


def rodrigues(w: np.ndarray) -> np.ndarray:
    theta = float(np.linalg.norm(w))
    if theta < 1e-12:
        return np.eye(3) + skew_matrix(w)
    k = skew_matrix(w / theta)
    return np.eye(3) + math.sin(theta) * k + (1.0 - math.cos(theta)) * (k @ k)


def rotate_points(x: np.ndarray, y: np.ndarray, f: float, rotation: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    px = rotation[0, 0] * x + rotation[0, 1] * y + rotation[0, 2] * f
    py = rotation[1, 0] * x + rotation[1, 1] * y + rotation[1, 2] * f
    pz = rotation[2, 0] * x + rotation[2, 1] * y + rotation[2, 2] * f
    pz = np.where(np.abs(pz) < 1e-9, 1e-9, pz)
    return f * px / pz, f * py / pz


def camera_design(xn: np.ndarray, yn: np.ndarray, dn: np.ndarray | None, anchored: bool = False) -> np.ndarray:
    """The design's motion-field equations divided by f. Columns: wx wy wz aTx aTy aTz, then bTx bTy bTz with depth.

    Anchored, dn is the depth's distance from the far plane and the only translation columns are T times it.
    """
    n = xn.size
    zero, one = np.zeros(n), np.ones(n)
    if anchored and dn is not None:
        return np.vstack([np.column_stack([xn * yn, -(one + xn * xn), yn, -dn, zero, xn * dn]),
                          np.column_stack([one + yn * yn, -xn * yn, -xn, zero, -dn, yn * dn])])
    upper = np.column_stack([xn * yn, -(one + xn * xn), yn, -one, zero, xn])
    lower = np.column_stack([one + yn * yn, -xn * yn, -xn, zero, -one, yn])
    if dn is not None:
        upper = np.hstack([upper, np.column_stack([-dn, zero, xn * dn])])
        lower = np.hstack([lower, np.column_stack([zero, -dn, yn * dn])])
    return np.vstack([upper, lower])


def irls_solve(design: np.ndarray, target: np.ndarray, start: np.ndarray, iterations: int, floor: float) -> tuple[np.ndarray, np.ndarray]:
    half = design.shape[0] // 2
    unknowns = design.shape[1]
    weight = start.copy()
    solution = np.zeros(unknowns)
    for iteration in range(max(1, iterations)):
        doubled = np.concatenate([weight, weight])
        weighted = design.T * doubled
        normal = weighted @ design
        normal.flat[:: unknowns + 1] += 1e-9 * (float(np.trace(normal)) / unknowns + 1e-12)
        try:
            solution = np.linalg.solve(normal, weighted @ target)
        except np.linalg.LinAlgError:
            solution = np.linalg.lstsq(normal, weighted @ target, rcond=None)[0]
        residual = design @ solution - target
        norm = np.hypot(residual[:half], residual[half:])
        active = weight > 0.0
        scale = max(1.4826 * float(np.median(norm[active])) if active.any() else floor, floor)
        if iteration < iterations // 2:
            weight = 1.0 / (1.0 + (norm / (2.385 * scale)) ** 2)
        else:
            u = norm / (4.685 * scale)
            weight = (1.0 - u * u) ** 2 * (u < 1.0)
        if float(weight.sum()) < unknowns:
            weight = np.ones_like(weight)
    return solution, weight


def solve_camera_pair(pair: PairTiles, f: float, refine: int, irls: int, use_depth: bool, stride: int = 1,
                      far: float | None = None) -> SolveResult | None:
    """Fits rotation and depth-scaled translation to one pair; the rotation is refined exactly for fast turns.

    With far set, translation is anchored at that depth value (the focal search); otherwise it is the design's fit.
    """
    valid = np.flatnonzero(pair.depth_ok)[::stride]
    if valid.size < 16:
        return None
    x = pair.tx[valid] - pair.width * 0.5
    y = pair.ty[valid] - pair.height * 0.5
    mx, my = pair.mx[valid], pair.my[valid]
    depth = pair.depth[valid]  # type: ignore[index]
    dn: np.ndarray | None = None
    centre, spread = 0.0, 1.0
    if far is not None:
        distance = depth - far
        spread = max(float(np.percentile(np.abs(distance), 75.0)), 1e-9)
        dn = np.clip(distance / spread, -100.0, 100.0)
    elif use_depth:
        centre = float(np.median(depth))
        q1, q3 = np.percentile(depth, [25.0, 75.0])
        spread = max(float(q3 - q1), float(np.ptp(depth)) * 0.01, 1e-9)
        dn = np.clip((depth - centre) / spread, -100.0, 100.0)
    design = camera_design(x / f, y / f, dn, far is not None)
    columns = np.maximum(np.max(np.abs(design), axis=0), 1e-12)
    scaled = design / columns
    floor = 0.05 / f
    motion = np.hypot(mx, my)
    base = float(np.median(motion))
    # Weights start from the zero-motion residual: an unweighted first fit lands between two populations of tiles.
    zero_scale = max(1.4826 * base, 0.05)
    weight = 1.0 / (1.0 + (motion / (2.385 * zero_scale)) ** 2)
    rotation = np.eye(3)
    theta = np.zeros(design.shape[1])
    half = valid.size
    best_err = math.inf
    best_rotation, best_theta, best_residual = np.eye(3), np.zeros(design.shape[1]), motion
    for _ in range(max(1, refine)):
        qx, qy = rotate_points(x, y, f, rotation)
        target = np.concatenate([(x + mx - qx) / f, (y + my - qy) / f])
        solution, weight = irls_solve(scaled, target, weight, irls, floor)
        theta = solution / columns
        rotation = rodrigues(-theta[:3]) @ rotation
        # Robust fits are not convex and a refinement can make things worse, so the best iterate is the one kept.
        qx, qy = rotate_points(x, y, f, rotation)
        translation = design[:, 3:] @ theta[3:]
        residual = f * np.hypot((x + mx - qx) / f - translation[:half], (y + my - qy) / f - translation[half:])
        err_now = float(np.median(residual))
        if err_now < best_err:
            best_err, best_rotation, best_theta, best_residual = err_now, rotation.copy(), theta.copy(), residual
    unguarded = best_err
    # No model may be worse than saying nothing moved; one that is has failed, and is recorded as having failed.
    reverted = unguarded >= base
    if reverted:
        best_rotation, best_theta, best_residual, best_err = np.eye(3), np.zeros(design.shape[1]), motion, base
    inliers = best_residual <= inlier_tolerance(motion, texel_scale(pair.width))
    angle = math.degrees(math.acos(max(-1.0, min(1.0, (float(np.trace(best_rotation)) - 1.0) * 0.5))))
    return SolveResult(best_err, base, share(best_err, base), inliers, float(inliers.mean()), angle,
                       float(np.percentile(best_residual, DEPTH_TEST_QUANTILE)), reverted, unguarded, f, best_rotation, best_theta, centre, spread)


def solve_predict(result: SolveResult, px: np.ndarray, py: np.ndarray, depth: np.ndarray, width: int, height: int) -> tuple[np.ndarray, np.ndarray]:
    """The nine-unknown solve's motion at each texel, from its own raw depth."""
    x = px + 0.5 - width * 0.5
    y = py + 0.5 - height * 0.5
    dn = np.clip((depth.astype(np.float64) - result.depth_centre) / result.depth_spread, -100.0, 100.0)
    translation = camera_design(x / result.focal, y / result.focal, dn)[:, 3:] @ result.theta[3:]
    qx, qy = rotate_points(x, y, result.focal, result.rotation)
    half = x.size
    return qx - x + result.focal * translation[:half], qy - y + result.focal * translation[half:]


def empty_camera_report(status: str, reason: str) -> dict[str, Any]:
    return {"status": status, "hfov_deg": None, "focal_texels": None, "focal_well_determined": False, "pairs_used": 0,
            "tiles_used_min": 0, "residual_texels_median": None, "baseline_texels_median": None, "baseline_ratio": None,
            "pair_pass_share": None, "inlier_share_median": None, "rotation_deg_median": None,
            "residual_without_depth_texels_median": None, "pairs_reverted_to_no_motion": 0, "unguarded_baseline_ratio": None,
            "zero_motion_tile_share_median": None, "photometric": None,
            "depth_evidence": {"state": "untested", "testing_pairs": 0, "confirming_pairs": 0, "contradicting_pairs": 0},
            "accepted": False, "reasons": [reason]}


def search_focal(pairs: list[PairTiles], reversed_depth: bool | None) -> tuple[float, bool]:
    """The focal length that best explains the motion, and whether the search could tell.

    The nine-unknown model cannot pick f: a wrong f only changes rotation's constant flow, and the free alpha*T terms
    absorb exactly that, so every f fits. Depth tied to the far plane (1/z is about zero there, for any perspective
    projection) removes that freedom, so the search uses it. The reported fit is still the nine-unknown one.
    """
    picks = subsample(len(pairs), SOLVE_MAX_SEARCH_PAIRS)
    chosen = [pairs[int(i)] for i in picks]
    far_values = [0.0] if reversed_depth is True else [1.0] if reversed_depth is False else [0.0, 1.0]

    def score(hfov: float) -> float:
        totals = []
        for far in far_values:
            total = 0.0
            for pair in chosen:
                stride = max(1, int(pair.mx.size / 1200))
                result = solve_camera_pair(pair, focal_from_hfov(pair.width, hfov), 2, 4, True, stride, far)
                if result is not None:
                    total += result.err * result.err
            totals.append(total)
        return min(totals)

    coarse = [float(x) for x in np.arange(HFOV_MIN_DEG, HFOV_MAX_DEG + 1e-6, HFOV_COARSE_STEP_DEG)]
    scores = [score(h) for h in coarse]
    best_index = int(np.argmin(scores))
    best_hfov = coarse[best_index]
    best_score = scores[best_index]
    worst_score = max(scores)
    for offset in np.arange(-HFOV_COARSE_STEP_DEG + HFOV_FINE_STEP_DEG, HFOV_COARSE_STEP_DEG, HFOV_FINE_STEP_DEG):
        candidate = coarse[best_index] + float(offset)
        if offset == 0.0 or candidate < HFOV_MIN_DEG or candidate > HFOV_MAX_DEG:
            continue
        value = score(candidate)
        if value < best_score:
            best_score, best_hfov = value, candidate
    # An answer at the end of the search range is only the range's limit.
    inside_range = HFOV_MIN_DEG + HFOV_COARSE_STEP_DEG <= best_hfov <= HFOV_MAX_DEG - HFOV_COARSE_STEP_DEG
    return best_hfov, inside_range and worst_score >= FOCAL_DETERMINED_GAIN * max(best_score, 1e-12)


def run_camera_solve(pairs: list[PairTiles], reversed_depth: bool | None) -> dict[str, Any]:
    usable = [p for p in pairs if int(p.depth_ok.sum()) >= MIN_USABLE_TILES]
    if not pairs:
        return empty_camera_report("no_moving_pairs", "no moving pairs to solve")
    if not usable:
        return empty_camera_report("no_depth", "no moving pair has enough tiles with usable depth")
    hfov, determined = search_focal(usable, reversed_depth)
    results: list[SolveResult] = []
    plain_errors: list[float] = []
    tiles_min = min(int(p.depth_ok.sum()) for p in usable)
    testing = 0
    confirming = 0
    contradicting = 0
    zero_shares: list[float] = []
    far_values = [0.0] if reversed_depth is True else [1.0] if reversed_depth is False else [0.0, 1.0]
    for pair in usable:
        f = focal_from_hfov(pair.width, hfov)
        result = solve_camera_pair(pair, f, SOLVE_REFINE_ITERATIONS, SOLVE_IRLS_ITERATIONS, True)
        plain = solve_camera_pair(pair, f, SOLVE_REFINE_ITERATIONS, SOLVE_IRLS_ITERATIONS, False)
        pair.solve = result
        if result is None or plain is None:
            continue
        results.append(result)
        plain_errors.append(plain.err)
        scale = texel_scale(pair.width)
        zero_shares.append(share(int(np.count_nonzero(np.hypot(pair.mx, pair.my) < 0.25 * scale)), pair.mx.size))
        # Depth can only be judged by a model that must use it as it is. The nine-unknown fit contains the constant-depth
        # fit, so it can never come out worse; translation anchored at the far plane has no such escape.
        anchors = [a for a in (solve_camera_pair(pair, f, SOLVE_REFINE_ITERATIONS, SOLVE_IRLS_ITERATIONS, True, 1, far) for far in far_values) if a is not None]
        if not anchors:
            continue
        anchored = min(anchors, key=lambda a: a.err_upper)
        beats_no_motion = min(anchored.ratio, plain.ratio) <= BASELINE_RATIO_MAX
        has_parallax = plain.err_upper >= DEPTH_TEST_MIN_TEXELS * scale and plain.err_upper >= DEPTH_TEST_MIN_BASE_SHARE * plain.base
        if beats_no_motion and has_parallax:
            testing += 1
            if anchored.err_upper <= DEPTH_CONFIRM_GAIN * plain.err_upper:
                confirming += 1
            elif anchored.err_upper >= DEPTH_CONTRADICT_GAIN * plain.err_upper:
                contradicting += 1
    if not results:
        return empty_camera_report("no_depth", "the solve had no usable pairs")
    errs = [r.err for r in results]
    bases = [r.base for r in results]
    width = usable[0].width
    scale = texel_scale(width)
    ratio = share(sum(errs), sum(bases))
    # A solve that fails its own baseline says nothing about depth, either way.
    state = "untested"
    if ratio <= BASELINE_RATIO_MAX and testing >= DEPTH_MIN_TESTING_PAIRS:
        if confirming >= DEPTH_CONFIRM_SHARE * testing:
            state = "confirmed"
        elif contradicting >= DEPTH_CONFIRM_SHARE * testing:
            state = "contradicted"
    pass_share = share(sum(1 for r in results if r.ratio <= BASELINE_RATIO_MAX), len(results))
    inlier_median = median_or([r.inlier_share for r in results])
    reasons: list[str] = []
    if len(results) < MIN_MOVING_FRAMES:
        reasons.append(f"{len(results)} solved pairs, needs {MIN_MOVING_FRAMES}")
    if tiles_min < MIN_USABLE_TILES:
        reasons.append(f"{tiles_min} usable tiles, needs {MIN_USABLE_TILES}")
    if ratio > BASELINE_RATIO_MAX:
        reasons.append(f"error is {ratio:.3f} of the no-motion baseline, limit {BASELINE_RATIO_MAX}")
    if median_or(errs) > FIT_ERROR_MAX_TEXELS * scale:
        reasons.append(f"median error {median_or(errs):.2f} texels above {FIT_ERROR_MAX_TEXELS * scale:.2f}")
    if pass_share < PAIR_PASS_SHARE_MIN:
        reasons.append(f"only {pass_share:.2f} of pairs beat the baseline, needs {PAIR_PASS_SHARE_MIN}")
    if inlier_median < FIT_INLIER_SHARE_MIN:
        reasons.append(f"median inlier share {inlier_median:.3f} below {FIT_INLIER_SHARE_MIN}")
    if state == "contradicted":
        reasons.append("a solve that beats no motion gets worse with this depth than without it")
    elif testing >= DEPTH_MIN_TESTING_PAIRS and confirming < DEPTH_CONFIRM_SHARE * testing:
        # This source needs depth to work. Not proving useful is not proof the depth is wrong, but it cannot carry the source.
        reasons.append(f"depth explained the parallax on only {confirming} of {testing} pairs that had some")
    return {
        "status": "solved",
        "hfov_deg": hfov,
        "focal_texels": focal_from_hfov(width, hfov),
        "focal_well_determined": determined,
        "pairs_used": len(results),
        "tiles_used_min": tiles_min,
        "residual_texels_median": median_or(errs),
        "baseline_texels_median": median_or(bases),
        "baseline_ratio": ratio,
        "pair_pass_share": pass_share,
        "inlier_share_median": inlier_median,
        "rotation_deg_median": median_or([r.rotation_deg for r in results]),
        "residual_without_depth_texels_median": median_or(plain_errors),
        # Why a fit can be worse than no motion: the share of tiles at zero shows two populations (locked and moving).
        "pairs_reverted_to_no_motion": sum(1 for r in results if r.reverted),
        "unguarded_baseline_ratio": share(sum(r.unguarded_err for r in results), sum(bases)),
        "zero_motion_tile_share_median": median_or(zero_shares),
        "photometric": None,
        "depth_evidence": {"state": state, "testing_pairs": testing, "confirming_pairs": confirming, "contradicting_pairs": contradicting},
        "accepted": not reasons,
        "reasons": reasons,
    }


def audit_solve_photometric(camera: dict[str, Any], lattices: list[PairLattice], noise_floor: float) -> None:
    """Warps each solved pair by the solve's own per-texel motion. A solve must predict the image, not only the tiles."""
    if camera["status"] != "solved":
        return
    entries: list[dict[str, Any]] = []
    for lattice in lattices:
        tiles = lattice.tiles
        if tiles is None or tiles.solve is None or lattice.depth is None:
            continue
        valid = np.isfinite(lattice.depth)
        if int(valid.sum()) < PHOTO_MIN_SAMPLES:
            continue
        solve: SolveResult = tiles.solve
        vx, vy = solve_predict(solve, lattice.px[valid], lattice.py[valid], lattice.depth[valid], lattice.width, lattice.height)
        claim = float(np.median(np.hypot(vx, vy)))
        outcome = warp_error(lattice, valid, vx, vy) if not solve.reverted else warp_error(lattice, valid, np.zeros(vx.size), np.zeros(vy.size))
        if outcome is None or outcome[1] < noise_floor or outcome[1] <= 0.0:
            continue
        counts = solve.reverted or claim >= PHOTO_MIN_CLAIM_TEXELS * texel_scale(lattice.width)
        if not counts:
            continue
        ratio = 1.0 if solve.reverted else outcome[0] / outcome[1]
        entries.append({"burst": lattice.burst, "pair": lattice.pair, "ratio": ratio, "unwarped_error": outcome[1], "claim_texels": claim,
                        "won": ratio <= PHOTO_PAIR_RATIO_MAX and not solve.reverted})
    ratio_median = median_or([e["ratio"] for e in entries], math.inf)
    won = sum(1 for e in entries if e["won"])
    camera["photometric"] = {"pairs_counted": len(entries), "pairs_won": won, "win_share": share(won, len(entries)),
                             "ratio_median": ratio_median if entries else None, "ratio_per_pair": entries}
    if len(entries) < MIN_MOVING_FRAMES:
        camera["reasons"].append(f"{len(entries)} pairs counted photometrically, needs {MIN_MOVING_FRAMES}")
    if entries and share(won, len(entries)) < PHOTO_WIN_SHARE_MIN:
        camera["reasons"].append(f"warping by the solve predicted only {won} of {len(entries)} pairs")
    if entries and ratio_median > PHOTO_PAIR_RATIO_MAX:
        camera["reasons"].append(f"median photometric ratio {ratio_median:.3f} above {PHOTO_PAIR_RATIO_MAX}")
    camera["accepted"] = not camera["reasons"]


# ---------------------------------------------------------------------------------------------------------------------
# Matrices, found by value: Unity's dynamic constant buffers put the same camera at a new (buffer, offset) every frame.
# ---------------------------------------------------------------------------------------------------------------------


@dataclass
class DistinctMatrix:
    family: str  # "pair" (view-projection or perspective) or "near" (near-identity).
    values: np.ndarray
    count: int
    first: tuple[int, int]
    order: int


def distinct_matrices(timeline: dict | None, counters: Counter, count_records: bool) -> dict[str, list[DistinctMatrix]]:
    """A frame's distinct matrix values, most repeated first: the main camera is the one every draw's buffer repeats."""
    groups: dict[bytes, DistinctMatrix] = {}
    records = timeline.get("matrices") if isinstance(timeline, dict) else None
    for order, record in enumerate(records if isinstance(records, list) else []):
        if count_records:
            counters["records"] += 1
        buffer_id = int_field(record, "buffer", 0)
        offset = int_field(record, "offset", 0)
        kind = str_field(record, "class")
        values = record.get("m") if isinstance(record, dict) else None
        valid = buffer_id is not None and offset is not None and kind is not None and isinstance(values, list) and len(values) == 16
        if valid and not all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in values):  # type: ignore[union-attr]
            valid = False
        array = None
        if valid:
            try:
                array = np.array(values, dtype=np.float64)
            except (OverflowError, ValueError):
                valid = False
        if not valid or array is None or not np.isfinite(array).all() or float(np.abs(array).max()) > MATRIX_MAX_ELEMENT:
            if count_records:
                counters["bad_records"] += 1
            continue
        family = "pair" if kind in ("viewproj", "perspective") else "near" if kind == "near_identity" else ""
        if not family:
            continue
        key = family.encode("ascii") + array.tobytes()
        group = groups.get(key)
        if group is None:
            groups[key] = DistinctMatrix(family, array, 1, (int(buffer_id), int(offset)), order)  # type: ignore[arg-type]
        else:
            group.count += 1
    out: dict[str, list[DistinctMatrix]] = {"pair": [], "near": []}
    for group in sorted(groups.values(), key=lambda g: (-g.count, g.order)):
        out[group.family].append(group)
    return out


def as_matrix(values: np.ndarray, layout: str) -> np.ndarray:
    matrix = values.reshape(4, 4)
    return matrix if layout == "row" else matrix.T


def invert_matrix(matrix: np.ndarray) -> np.ndarray | None:
    try:
        if float(np.linalg.cond(matrix)) > MATRIX_MAX_COND:
            return None
        inverse = np.linalg.inv(matrix)
    except np.linalg.LinAlgError:
        return None
    return inverse if np.isfinite(inverse).all() else None


def matrix_arrangements(current: dict[str, list[DistinctMatrix]], previous: dict[str, list[DistinctMatrix]],
                        counters: Counter) -> list[tuple[tuple[str, str, str], int, int, tuple[int, int], np.ndarray]]:
    """Each arrangement to test: (mode, layout, direction), rank, repeats, first location, current clip to previous clip."""
    out: list[tuple[tuple[str, str, str], int, int, tuple[int, int], np.ndarray]] = []
    earlier = previous["pair"]
    if earlier:
        earlier_values = np.stack([m.values for m in earlier])
        rank = -1
        for matrix in current["pair"]:
            distances = np.linalg.norm(earlier_values - matrix.values, axis=1)
            nearest = int(np.argmin(distances))
            size = float(np.linalg.norm(matrix.values))
            # A value unchanged since the last frame says nothing about motion, so it does not use up the search bound.
            if float(distances[nearest]) == 0.0:
                counters["identical_pairs"] += 1
                continue
            rank += 1
            if size <= 0.0 or float(distances[nearest]) / size > MATRIX_PAIR_MAX_DISTANCE:
                counters["no_nearest_match"] += 1
                continue
            for layout in ("row", "col"):
                cur_m, prev_m = as_matrix(matrix.values, layout), as_matrix(earlier_values[nearest], layout)
                inverse_cur = invert_matrix(cur_m)
                if inverse_cur is not None:
                    out.append((("pair", layout, "inv(cur)*prev"), rank, matrix.count, matrix.first, prev_m @ inverse_cur))
                inverse_prev = invert_matrix(prev_m)
                if inverse_prev is not None:
                    out.append((("pair", layout, "inv(prev)*cur"), rank, matrix.count, matrix.first, cur_m @ inverse_prev))
    for rank, matrix in enumerate(current["near"][:MATRIX_NEAR_TOP]):
        for layout in ("row", "col"):
            direct = as_matrix(matrix.values, layout)
            out.append((("near_identity", layout, "direct"), rank, matrix.count, matrix.first, direct))
            inverse = invert_matrix(direct)
            if inverse is not None:
                out.append((("near_identity", layout, "inverse"), rank, matrix.count, matrix.first, inverse))
    return out


def screen_matrix_items(lattice: PairLattice, valid: np.ndarray, items: list, minimum_claim: float) -> list:
    """Keeps the most promising arrangements of every changed value, judged cheaply on a sparse subset of texels."""
    indices = np.flatnonzero(valid)
    picks = indices[subsample(indices.size, MATRIX_SCREEN_SAMPLES)]
    xn = (lattice.px[picks] + 0.5) / lattice.width * 2.0 - 1.0
    yn = 1.0 - (lattice.py[picks] + 0.5) / lattice.height * 2.0
    clip = np.stack([xn, yn, lattice.depth[picks].astype(np.float64), np.ones(picks.size)])  # type: ignore[index]
    scored: list[tuple[float, int]] = []
    for start in range(0, len(items), 32):
        chunk = items[start:start + 32]
        projected = np.stack([item[4] for item in chunk]) @ clip
        w = projected[:, 3, :]
        usable = np.abs(w) > 1e-9
        safe_w = np.where(usable, w, 1.0)
        du = np.where(usable, (projected[:, 0, :] / safe_w - xn) * lattice.width * 0.5, 1e9)
        dv = np.where(usable, -(projected[:, 1, :] / safe_w - yn) * lattice.height * 0.5, 1e9)
        for position in range(len(chunk)):
            if float(np.median(np.hypot(du[position], dv[position]))) < minimum_claim:
                continue
            outcome = warp_error(lattice, picks, du[position], dv[position])
            if outcome is not None and outcome[1] > 0.0:
                scored.append((outcome[0] / outcome[1], start + position))
    scored.sort()
    return [items[index] for _, index in scored[:MATRIX_VALUE_TOP * 4]]


def analyze_matrices(lattices: list[PairLattice], moving_pairs: int, api: str, noise_floor: float) -> dict[str, Any]:
    """Each frame's most-repeated matrices, judged by warping the previous image with per-texel depth."""
    counters: Counter = Counter()
    records: list[tuple[PairLattice, dict[tuple[str, str, str], tuple[float, float, float, tuple[int, int], int, int]]]] = []
    for lattice in lattices:
        current = distinct_matrices(lattice.timeline_cur, counters, True)
        listed = lattice.timeline_cur.get("matrices") if isinstance(lattice.timeline_cur, dict) else None
        if isinstance(listed, list) and len(listed) >= MATRIX_RECORD_CAP:
            counters["frames_at_record_cap"] += 1
        if lattice.depth is None:
            continue
        valid = np.isfinite(lattice.depth)
        count = int(valid.sum())
        if count < PHOTO_MIN_SAMPLES:
            continue
        items = matrix_arrangements(current, distinct_matrices(lattice.timeline_prev, counters, False), counters)
        if not items:
            continue
        counters["pairs_with_candidates"] += 1
        minimum_claim = PHOTO_MIN_CLAIM_TEXELS * texel_scale(lattice.width)
        items = screen_matrix_items(lattice, valid, items, minimum_claim)
        xn = (lattice.px[valid] + 0.5) / lattice.width * 2.0 - 1.0
        yn = 1.0 - (lattice.py[valid] + 0.5) / lattice.height * 2.0
        clip = np.stack([xn, yn, lattice.depth[valid].astype(np.float64), np.ones(count)])
        outcomes: dict[tuple[str, str, str], tuple[float, float, float, tuple[int, int], int, int]] = {}
        for start in range(0, len(items), 16):
            chunk = items[start:start + 16]
            projected = np.stack([item[4] for item in chunk]) @ clip  # (N, 4, K)
            w = projected[:, 3, :]
            usable = np.abs(w) > 1e-9
            safe_w = np.where(usable, w, 1.0)
            du = np.where(usable, (projected[:, 0, :] / safe_w - xn) * lattice.width * 0.5, 1e9)
            dv = np.where(usable, -(projected[:, 1, :] / safe_w - yn) * lattice.height * 0.5, 1e9)
            for position, item in enumerate(chunk):
                claim = float(np.median(np.hypot(du[position], dv[position])))
                if not math.isfinite(claim) or claim < minimum_claim:
                    continue
                outcome = warp_error(lattice, valid, du[position], dv[position])
                if outcome is None or outcome[1] <= 0.0:
                    continue
                ratio = outcome[0] / outcome[1]
                known = outcomes.get(item[0])
                if known is None or ratio < known[0]:
                    outcomes[item[0]] = (ratio, claim, outcome[1], item[3], item[1], item[2])
        records.append((lattice, outcomes))

    arrangements = sorted({key for _, outcomes in records for key in outcomes})
    ranked: list[dict[str, Any]] = []
    for key in arrangements:
        counted: list[tuple[PairLattice, tuple[float, float, float, tuple[int, int], int, int]]] = []
        won: list[tuple[int, int]] = []
        for lattice, outcomes in records:
            entry = outcomes.get(key)
            if entry is None or entry[2] < noise_floor:
                continue
            counted.append((lattice, entry))
            best = min(o[0] for o in outcomes.values() if o[2] >= noise_floor)
            if entry[0] <= PHOTO_PAIR_RATIO_MAX and entry[0] <= best * PHOTO_TIE_MARGIN:
                won.append((lattice.burst, lattice.pair))
        if not counted:
            continue
        ratio_median = median_or([e[0] for _, e in counted], math.inf)
        win_share = share(len(won), len(counted))
        reasons: list[str] = []
        if len(counted) < MIN_MOVING_FRAMES:
            reasons.append(f"{len(counted)} pairs counted, needs {MIN_MOVING_FRAMES}")
        if win_share < PHOTO_WIN_SHARE_MIN:
            reasons.append(f"won {win_share:.2f} of its pairs, needs {PHOTO_WIN_SHARE_MIN}")
        if ratio_median > PHOTO_PAIR_RATIO_MAX:
            reasons.append(f"median photometric ratio {ratio_median:.3f} above {PHOTO_PAIR_RATIO_MAX}")
        locations = Counter(e[3] for _, e in counted)
        location = sorted(locations.items(), key=lambda kv: (-kv[1], kv[0]))[0][0]
        ranked.append({
            "mode": key[0], "layout": key[1], "direction": key[2], "pairs_counted": len(counted), "pairs_won": len(won), "win_share": win_share,
            "photometric_ratio_median": ratio_median, "rank_median": median_or([e[4] for _, e in counted]),
            "repeats_median": median_or([e[5] for _, e in counted]), "buffer": location[0], "offset": location[1],
            "accepted": not reasons, "reasons": reasons,
            "ratio_per_pair": [{"burst": lat.burst, "pair": lat.pair, "ratio": e[0], "unwarped_error": e[2], "claim_texels": e[1], "won": (lat.burst, lat.pair) in won} for lat, e in counted],
            "_won_pairs": sorted(won),
        })
    ranked.sort(key=lambda r: (not r["accepted"], -r["pairs_won"], r["photometric_ratio_median"], r["mode"], r["layout"], r["direction"]))
    won_pairs = ranked[0]["_won_pairs"] if ranked and ranked[0]["accepted"] else []
    for entry in ranked:
        del entry["_won_pairs"]
    return {
        "records_total": counters["records"],
        "records_bad": counters["bad_records"],
        "identical_values_skipped": counters["identical_pairs"],
        "no_nearest_match": counters["no_nearest_match"],
        "frames_at_record_cap": counters["frames_at_record_cap"],
        "pairs_with_candidates": counters["pairs_with_candidates"],
        "moving_pairs": moving_pairs,
        "arrangements_tested": len(ranked),
        "best": ranked[:MATRIX_KEEP],
        "accepted": bool(ranked and ranked[0]["accepted"]),
        "note": ("no matrix records: on D3D12 only root constant-buffer views are seen, so this does not show the game lacks them"
                 if api == "d3d12" and counters["records"] == 0 else ""),
        "_won_pairs": won_pairs,
    }


# ---------------------------------------------------------------------------------------------------------------------
# Depth.
# ---------------------------------------------------------------------------------------------------------------------


def pick_main_depth(census: Census, audit: DumpAudit) -> tuple[int | None, str | None]:
    votes: Counter = Counter()
    for stat in census.stats:
        value = int_field(stat, "main_depth", 0)
        if value is not None:
            votes[value] += 1
    depth_refs = [ref for ref in audit.refs if ref.kind == "depth"]
    dumped = {ref.resource for ref in depth_refs}
    ranked_votes = sorted(votes.items(), key=lambda kv: (-kv[1], kv[0]))
    for resource, _ in ranked_votes:
        if resource in dumped:
            return resource, "stats"
    seen = Counter(ref.resource for ref in depth_refs if ref.status == "ok") or Counter(ref.resource for ref in depth_refs)
    if seen:
        return sorted(seen.items(), key=lambda kv: (-kv[1], kv[0]))[0][0], "dump_count"
    if ranked_votes:
        return ranked_votes[0][0], "stats_no_dumps"
    return None, None


@dataclass
class DepthStats:
    dumps: int = 0
    usable_dumps: int = 0
    constant_dumps: int = 0
    non_finite_dumps: int = 0
    texels: int = 0
    at_zero: int = 0
    at_one: int = 0
    low_band: int = 0
    high_band: int = 0
    dump_w: int = 0
    dump_h: int = 0
    src_w: int = 0
    src_h: int = 0
    src_format: int = 0
    compared_frames: int = 0
    differing_frames: int = 0
    changed_shares: list = field(default_factory=list)
    mean_changes: list = field(default_factory=list)
    max_change: float = 0.0


def update_depth_stats(stats: DepthStats, depth: np.ndarray, ref: DumpRef) -> None:
    stats.dumps += 1
    stats.dump_w, stats.dump_h, stats.src_w, stats.src_h, stats.src_format = ref.w, ref.h, ref.src_w, ref.src_h, ref.src_format
    finite_mask = np.isfinite(depth)
    finite = depth[finite_mask]
    if share(finite.size, depth.size) < DEPTH_MIN_FINITE_SHARE or not finite.size:
        stats.non_finite_dumps += 1
        return
    stats.texels += int(finite.size)
    stats.at_zero += int(np.count_nonzero(finite == 0.0))
    stats.at_one += int(np.count_nonzero(finite == 1.0))
    stats.low_band += int(np.count_nonzero(finite <= DEPTH_FAR_BAND))
    stats.high_band += int(np.count_nonzero(finite >= 1.0 - DEPTH_FAR_BAND))
    if float(np.ptp(finite)) < DEPTH_MIN_RANGE:
        stats.constant_dumps += 1
    else:
        stats.usable_dumps += 1


def compare_depth_dumps(stats: DepthStats, first: np.ndarray, present: np.ndarray) -> None:
    if first.shape != present.shape:
        return
    both = np.isfinite(first) & np.isfinite(present)
    if not both.any():
        return
    difference = np.abs(first.astype(np.float64) - present.astype(np.float64))[both]
    changed = difference > DEPTH_CHANGE_EPS
    stats.compared_frames += 1
    amount = share(int(changed.sum()), difference.size)
    stats.changed_shares.append(amount)
    if changed.any():
        stats.differing_frames += 1
        stats.mean_changes.append(float(difference[changed].mean()))
        stats.max_change = max(stats.max_change, float(difference.max()))


def detect_reversed(stats: DepthStats) -> tuple[bool | None, dict[str, float]]:
    low = share(stats.low_band, stats.texels)
    high = share(stats.high_band, stats.texels)
    evidence = {"share_at_0": share(stats.at_zero, stats.texels), "share_at_1": share(stats.at_one, stats.texels),
                "share_low_band": low, "share_high_band": high}
    if low >= DEPTH_FAR_BAND_MIN_SHARE and low >= DEPTH_FAR_BAND_DOMINANCE * high:
        return True, evidence
    if high >= DEPTH_FAR_BAND_MIN_SHARE and high >= DEPTH_FAR_BAND_DOMINANCE * low:
        return False, evidence
    return None, evidence


# ---------------------------------------------------------------------------------------------------------------------
# Passes.
# ---------------------------------------------------------------------------------------------------------------------


def analyze_passes(census: Census, api: str, main_depth: int | None, velocity_ids: set[int]) -> dict[str, Any]:
    pass_counts: list[int] = []
    deferred_passes = 0
    frames_deferred = 0
    fullscreen_passes = 0
    draws: list[int] = []
    dispatches: list[int] = []
    frames_with_msaa = 0
    max_samples = 1
    msaa_targets: set[int] = set()
    written_by_frame: dict[int, set[int]] = {}
    groups: dict[tuple[int, int], dict[str, Any]] = {}
    is_d3d12 = api == "d3d12"
    timelines = sorted(census.timelines, key=lambda t: (int(t["frame"]), int_field(t, "burst") or 0))
    for timeline in timelines:
        frame = int(timeline["frame"])
        resources: dict[int, dict] = {}
        records = timeline.get("resources")
        for record in records if isinstance(records, list) else []:
            rid = int_field(record, "id", 0)
            if rid is not None:
                resources[rid] = record
        sizes: set[tuple[Any, Any]] = set()
        for rid, record in resources.items():
            if record.get("backbuffer") is True or rid == main_depth:
                sizes.add((int_field(record, "w"), int_field(record, "h")))

        def colour_sized(rid: int) -> bool:
            record = resources.get(rid)
            if record is None:
                return False
            size = (int_field(record, "w"), int_field(record, "h"))
            return size in sizes and int_field(record, "format", 0) in COLOUR_FORMATS

        passes = timeline.get("passes")
        passes = [p for p in passes if isinstance(p, dict)] if isinstance(passes, list) else []
        pass_counts.append(len(passes))
        draws.append(int_field(timeline, "draws", 0) or 0)
        dispatches.append(int_field(timeline, "dispatches", 0) or 0)
        if (int_field(timeline, "deferred_lists", 0) or 0) > 0:
            frames_deferred += 1
        previous_written = written_by_frame.get(frame - 1)
        written: set[int] = set()
        frame_msaa = False
        for item in passes:
            rtv = id_list(item.get("rtv"))
            uav = id_list(item.get("uav"))
            dsv = int_field(item, "dsv", 0)
            reads = slot_ids(item.get("psrv")) + slot_ids(item.get("csrv"))
            if item.get("deferred") is True:
                deferred_passes += 1
            bound = list(rtv) + ([dsv] if dsv is not None else [])
            for rid in bound:
                samples = int_field(resources.get(rid), "samples", 1) or 1
                if samples > 1:
                    frame_msaa = True
                    msaa_targets.add(rid)
                    max_samples = max(max_samples, samples)
            if item.get("fullscreen") is True:
                fullscreen_passes += 1
                if (int_field(item, "draws", 0) or 0) > 0 and any(colour_sized(r) for r in reads) and any(colour_sized(r) for r in rtv):
                    key = (int_field(item, "vs") if int_field(item, "vs") is not None else -1,
                           int_field(item, "ps") if int_field(item, "ps") is not None else -1)
                    group = groups.setdefault(key, {"vs": key[0], "ps": key[1], "passes_seen": 0, "passes_checked": 0,
                                                    "passes_reading_history": 0, "reads_velocity_candidate": False,
                                                    "reads_main_depth": False})
                    group["passes_seen"] += 1
                    group["reads_velocity_candidate"] |= any(r in velocity_ids for r in reads)
                    group["reads_main_depth"] |= main_depth in reads
                    if previous_written is not None:
                        group["passes_checked"] += 1
                        if any(r not in written and r in previous_written for r in reads):
                            group["passes_reading_history"] += 1
            written.update(bound)
            written.update(uav)
            ops = item.get("ops")
            for op in ops if isinstance(ops, list) else []:
                dst = int_field(op, "dst", 0)
                if dst is not None:
                    written.add(dst)
        written_by_frame[frame] = written
        if frame_msaa:
            frames_with_msaa += 1

    if is_d3d12:
        blur: dict[str, Any] = {"available": False, "reason": BLUR_D3D12_REASON, "candidates_total": None,
                                "unchecked_total": None, "history_readers_excluded": None, "candidates": None,
                                "cannot_show": []}
    else:
        entries = []
        for group in groups.values():
            if group["passes_reading_history"] > 0:
                status = "history_reader"
            elif group["passes_checked"] > 0:
                status = "candidate"
            else:
                status = "unchecked"
            entries.append({**group, "status": status})
        order = {"candidate": 0, "unchecked": 1, "history_reader": 2}
        entries.sort(key=lambda e: (order[e["status"]], -e["passes_seen"], e["ps"], e["vs"]))
        tally = Counter(e["status"] for e in entries)
        blur = {"available": True, "reason": "", "candidates_total": tally["candidate"], "unchecked_total": tally["unchecked"],
                "history_readers_excluded": tally["history_reader"], "candidates": entries[:16], "cannot_show": BLUR_CANNOT_SHOW}

    stats_deferred = [v for v in (float_field(s, "deferred_lists_per_frame") for s in census.stats) if v is not None]
    uses_deferred: bool | None
    deferred_note = ""
    if is_d3d12:
        uses_deferred = None
        deferred_note = "not applicable on D3D12: the field is always false"
    else:
        uses_deferred = deferred_passes > 0 or frames_deferred > 0 or any(v > 0.0 for v in stats_deferred)
    return {
        "frames": len(timelines),
        "passes_total": sum(pass_counts),
        "passes_per_frame_median": median_or(pass_counts),
        "passes_per_frame_max": max(pass_counts) if pass_counts else 0,
        "fullscreen_passes": fullscreen_passes,
        "draws_per_frame_median": median_or(draws),
        "dispatches_per_frame_median": median_or(dispatches),
        "passes_deferred": deferred_passes,
        "frames_with_deferred_lists": frames_deferred,
        "uses_deferred_lists": uses_deferred,
        "deferred_note": deferred_note,
        "msaa": {"frames_with_msaa_targets": frames_with_msaa, "max_samples": max_samples, "targets": len(msaa_targets)},
        "blur": blur,
    }


# ---------------------------------------------------------------------------------------------------------------------
# One session.
# ---------------------------------------------------------------------------------------------------------------------


def describe_session(census: Census) -> dict[str, Any]:
    record = census.session or {}
    backbuffer = record.get("backbuffer") if isinstance(record.get("backbuffer"), dict) else {}
    adapter = record.get("adapter") if isinstance(record.get("adapter"), dict) else {}
    return {
        "present": census.session is not None,
        "version": int_field(record, "version"),
        "api": str_field(record, "api") or "unknown",
        "exe": str_field(record, "exe"),
        "build": str_field(record, "build"),
        "engine_hint": str_field(record, "engine_hint"),
        "anti_cheat_files": str_field(record, "anti_cheat_files") or "",
        "adapter_name": str_field(adapter, "name"),
        "backbuffer": {"id": int_field(backbuffer, "id"), "w": int_field(backbuffer, "w"), "h": int_field(backbuffer, "h"),
                       "format": int_field(backbuffer, "format"), "samples": int_field(backbuffer, "samples")},
    }


def records_report(census: Census) -> dict[str, int]:
    keys = ("lines", "blank_lines", "bad_lines", "session", "timeline", "burst", "stats", "refused", "unknown")
    return {key: int(census.counts[key]) for key in keys}


def problems_report(census: Census) -> dict[str, Any]:
    return {"total": census.problems_total, "listed": census.problems}


def empty_report(census: Census, status: str, reason: str) -> dict[str, Any]:
    """A session that could not be measured at all: every section present, nothing claimed."""
    camera = empty_camera_report("not_run", reason)
    return {
        "folder": census.name,
        "status": status,
        "session": describe_session(census),
        "records": records_report(census),
        "problems": problems_report(census),
        "dumps": {"total": 0, "ok": 0, "missing": 0, "corrupt": 0, "invalid_record": 0, "skipped": 0, "skipped_reasons": {},
                  "orphan_files": 0, "problems_total": 0, "problems": []},
        "bursts": {"total": 0, "complete": 0},
        "image_source": {"chosen": "final_luma", "resource": None, "reason": reason, "candidates": []},
        "final_luma_comparison": None,
        "static_share": 0.0,
        "static_mask": {"applied": False, "reason": reason, "frames_used": 0, "picture_spread": 0.0, "threshold": None, "share": 0.0,
                        "share_before_refusal": 0.0, "tiles_excluded_share": 0.0},
        "pairs": {"total": 0, "moving": 0, "still": 0, "low_texture": 0, "unusable": 0, "photometric_only": 0, "real_motion": 0, "detail": []},
        "depth": {"status": "missing", "resource": None, "source": None, "depth_ok": False, "reversed": None,
                  "first_read_vs_present": {"available": False, "reason": reason}, "reasons": [reason]},
        "velocity": {"candidates": [], "best": None},
        "matrices": {"records_total": 0, "records_bad": 0, "identical_values_skipped": 0, "no_nearest_match": 0, "pairs_with_candidates": 0,
                     "moving_pairs": 0, "arrangements_tested": 0, "best": [], "accepted": False, "note": ""},
        "camera_solve": camera,
        "passes": {"frames": 0, "passes_total": 0, "blur": {"available": False, "reason": reason, "candidates": None}},
        "verdict": {"overall": "inconclusive", "source": None, "source_name": None, "depth_ok": False, "reasons": [reason],
                    "source_checks": {}},
    }


def choose_ref(refs: list[DumpRef], kind: str, resource: int | None = None, when: str | None = None) -> DumpRef | None:
    matches = [r for r in refs if r.kind == kind and r.status == "ok" and (resource is None or r.resource == resource)
               and (when is None or r.when == when)]
    if not matches:
        return None
    return sorted(matches, key=lambda r: (0 if r.when == "first_read" else 1, r.resource, r.file))[0]


def choose_luma(refs: list[DumpRef]) -> DumpRef | None:
    matches = [r for r in refs if r.kind == "luma" and r.status == "ok"]
    if not matches:
        return None
    return sorted(matches, key=lambda r: (0 if r.when == "present" else 1, r.resource, r.file))[0]


def timeline_index(census: Census) -> dict[int, dict]:
    index: dict[int, dict] = {}
    for timeline in census.timelines:
        index.setdefault(int(timeline["frame"]), timeline)
    return index


def analyze_census(census: Census) -> dict[str, Any]:
    if census.fatal:
        return empty_report(census, "no_records", census.fatal)
    if census.refused is not None:
        reason = str_field(census.refused, "reason") or "unknown"
        detail = str_field(census.refused, "detail") or ""
        text = f"observer refused: {reason}" + (f" ({detail})" if detail else "")
        report = empty_report(census, "refused", text)
        report["verdict"]["reasons"].append("nothing was measured, so this says nothing about whether SceneFeed could work")
        return report
    if census.session is None and not census.bursts and not census.timelines:
        return empty_report(census, "no_records", "no usable records in census.jsonl")
    version = int_field(census.session, "version") if census.session is not None else None
    if census.session is not None and version != FORMAT_VERSION:
        return empty_report(census, "unsupported_version", f"census format version {version}, this analyzer reads {FORMAT_VERSION}")

    info = describe_session(census)
    api = info["api"]
    is_d3d12 = api == "d3d12"
    audit = audit_dumps(census)
    main_depth, main_depth_source = pick_main_depth(census, audit)
    timelines = timeline_index(census)
    by_frame: dict[tuple[int, int], list[DumpRef]] = {}
    for ref in audit.refs:
        by_frame.setdefault((ref.burst, ref.index), []).append(ref)
    loader = DumpLoader(census.folder)
    static_mask = compute_static_mask(census, audit)
    static = static_mask.static
    image_source = choose_scene_colour(census, audit, by_frame, main_depth, is_d3d12)
    scene_resource: int | None = image_source["resource"]

    depth_stats = DepthStats()
    # The clean image, when there is one, is the audit image; the final luma is always measured too, for comparison.
    runs = [ImageRun("final_luma", static)]
    if scene_resource is not None:
        runs.insert(0, ImageRun("scene_colour", None))
    rg_counts = Counter(ref.resource for ref in audit.refs if ref.kind == "rg" and ref.status == "ok" and ref.resource != scene_resource)
    allowed_rg = {rid for rid, _ in sorted(rg_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:MAX_VELOCITY_CANDIDATES]}
    complete_bursts = 0

    for burst in sorted(census.bursts):
        records = census.bursts[burst]
        loader.clear()
        if len(records) == 3:
            complete_bursts += 1
        for index in sorted(records):
            refs = by_frame.get((burst, index), [])
            if main_depth is None:
                continue
            first = choose_ref(refs, "depth", main_depth, "first_read")
            present = choose_ref(refs, "depth", main_depth, "present")
            chosen = first or present
            depth = loader.get(chosen)
            if chosen is not None and depth is not None:
                update_depth_stats(depth_stats, depth, chosen)
            if not is_d3d12 and first is not None and present is not None:
                first_pixels, present_pixels = loader.get(first), loader.get(present)
                if first_pixels is not None and present_pixels is not None:
                    compare_depth_dumps(depth_stats, first_pixels, present_pixels)

        for pair_index in (1, 2):
            current, previous = records.get(pair_index), records.get(pair_index - 1)
            failure = ""
            frame: int | None = None
            if current is None or previous is None:
                failure = "burst frame record missing"
            else:
                frame = int(current["frame"])
                if frame != int(previous["frame"]) + 1:
                    failure = "frames are not consecutive"
            cur_refs, prev_refs = by_frame.get((burst, pair_index), []), by_frame.get((burst, pair_index - 1), [])
            next_refs = by_frame.get((burst, pair_index + 1), [])
            for run in runs:
                entry: dict[str, Any] = {"burst": burst, "pair": pair_index, "frame": frame, "state": "unusable", "detail": failure,
                                         "tiles": 0, "confident_tiles": 0, "moved_share": 0.0, "median_motion_texels": 0.0}
                run.pair_entries.append(entry)
                if failure or frame is None:
                    run.states["unusable"] += 1
                    continue
                if run.name == "final_luma":
                    cur_image, prev_image = loader.get(choose_luma(cur_refs)), loader.get(choose_luma(prev_refs))
                    missing = "luma missing or corrupt"
                else:
                    cur_rg = loader.get(choose_ref(cur_refs, "rg", scene_resource, "first_read"))
                    prev_rg = loader.get(choose_ref(prev_refs, "rg", scene_resource, "first_read"))
                    cur_image, prev_image = normalized_scene_pair(cur_rg, prev_rg) if cur_rg is not None and prev_rg is not None and cur_rg.shape == prev_rg.shape else (None, None)
                    missing = "scene colour dump missing on this pair"
                if cur_image is None or prev_image is None:
                    entry["detail"] = missing
                    run.states["unusable"] += 1
                    continue
                if cur_image.shape != prev_image.shape or min(cur_image.shape) < MIN_DUMP_SIDE:
                    entry["detail"] = "audit image sizes differ or are too small"
                    run.states["unusable"] += 1
                    continue
                measure_run_pair(run, entry, burst, pair_index, frame, cur_image, prev_image, timelines, loader, cur_refs, prev_refs, next_refs, main_depth, allowed_rg)
    loader.clear()

    depth_report = build_depth_report(depth_stats, main_depth, main_depth_source, audit, census, runs[0].lattices, is_d3d12)
    velocity_ids = {ref.resource for ref in audit.refs if ref.kind == "rg"}
    for stat in census.stats:
        velocity_ids.update(id_list(stat.get("velocity_candidates")))
    passes = analyze_passes(census, api, main_depth, velocity_ids)
    dumps = dump_counts(census, audit)
    finished = [finish_image_run(run, census, depth_report, dumps, api, main_depth, is_d3d12) for run in runs]
    primary = finished[0]
    depth_report["motion_evidence"] = primary["camera_solve"]["depth_evidence"]["state"]
    static_report = dict(static_mask.report)
    static_report["tiles_excluded_share"] = 0.0
    if static is not None:
        static_report["tiles_excluded_share"] = float(np.mean(tile_static_shares(static, make_tile_grid(static.shape[1], static.shape[0])) >= STATIC_TILE_SHARE))
    static_report["applied_to_audit_image"] = runs[0].name == "final_luma" and static is not None
    return {
        "folder": census.name,
        "status": "analyzed",
        "session": info,
        "image_source": image_source,
        "static_share": float(static_report["share"]),
        "static_mask": static_report,
        "photometric_noise": primary["photometric_noise"],
        "records": records_report(census),
        "problems": problems_report(census),
        "dumps": dumps,
        "bursts": {"total": len(census.bursts), "complete": complete_bursts},
        "pairs": primary["pairs"],
        "depth": depth_report,
        "velocity": primary["velocity"],
        "matrices": primary["matrices"],
        "camera_solve": primary["camera_solve"],
        "passes": passes,
        "verdict": primary["verdict"],
        "final_luma_comparison": finished[1] if len(finished) > 1 else None,
    }


@dataclass
class ImageRun:
    """One audit image's measurements: the same pipeline runs on the scene colour and on the final luma."""
    name: str
    static: np.ndarray | None
    pair_entries: list = field(default_factory=list)
    states: Counter = field(default_factory=Counter)
    moving_pairs: list = field(default_factory=list)
    lattices: list = field(default_factory=list)
    accumulators: dict = field(default_factory=dict)


def measure_run_pair(run: ImageRun, entry: dict[str, Any], burst: int, pair_index: int, frame: int, cur_image: np.ndarray, prev_image: np.ndarray,
                     timelines: dict[int, dict], loader: DumpLoader, cur_refs: list[DumpRef], prev_refs: list[DumpRef], next_refs: list[DumpRef],
                     main_depth: int | None, allowed_rg: set[int]) -> None:
    height, width = cur_image.shape
    static = run.static
    motion = measure_motion(cur_image, prev_image, static)
    confident = motion.confidence >= CONF_MIN
    count = int(confident.sum())
    magnitude = np.hypot(motion.mx, motion.my)
    moved = confident & (magnitude >= MOVE_MIN_TEXELS * texel_scale(width))
    entry.update({"tiles": int(confident.size), "confident_tiles": count, "moved_share": share(int(moved.sum()), count),
                  "median_motion_texels": median_or(magnitude[confident])})

    # Every readable pair is audited photometrically, because motion blur can leave the block matcher nothing.
    lattice = make_pair_lattice(burst, pair_index, frame, cur_image, prev_image, static)
    lattice.timeline_cur, lattice.timeline_prev = timelines.get(frame), timelines.get(frame - 1)
    run.lattices.append(lattice)
    current_depth: np.ndarray | None = None
    if main_depth is not None:
        depth_ref = choose_ref(cur_refs, "depth", main_depth, "first_read") or choose_ref(cur_refs, "depth", main_depth, "present")
        current_depth = loader.get(depth_ref)
        if current_depth is not None:
            lattice.depth = sample_at_lattice(current_depth, lattice).astype(np.float32)
    rg_dumps: dict[int, np.ndarray] = {}
    for resource in sorted(allowed_rg):
        rg_ref = choose_ref(cur_refs, "rg", resource)
        rg = loader.get(rg_ref)
        if rg_ref is None or rg is None:
            continue
        rg_dumps[resource] = rg
        lattice.rg[resource] = sample_at_lattice(rg, lattice).astype(np.float32)
        # The same texture one frame earlier and later, to test whether the frame pairing is off by one.
        for offset, refs in ((-1, prev_refs), (1, next_refs)):
            other = loader.get(choose_ref(refs, "rg", resource))
            if other is not None:
                lattice.rg_offset.setdefault(offset, {})[resource] = sample_at_lattice(other, lattice).astype(np.float32)
        accumulator = run.accumulators.setdefault(resource, VelocityAccumulator(resource=resource))
        accumulator.dump_w, accumulator.dump_h, accumulator.src_w, accumulator.src_h = rg_ref.w, rg_ref.h, rg_ref.src_w, rg_ref.src_h
        accumulator.src_format, accumulator.luma_w, accumulator.luma_h = rg_ref.src_format, width, height

    if count < MIN_USABLE_TILES:
        entry["state"] = "low_texture"
        run.states["low_texture"] += 1
        return
    if entry["moved_share"] < MOVING_TILE_SHARE:
        entry["state"] = "still"
        run.states["still"] += 1
        lattice.still = True
        return
    entry["state"] = "moving"
    run.states["moving"] += 1
    lattice.block_moving = True

    grid = motion.grid
    pair = PairTiles(burst=burst, pair=pair_index, frame=frame, width=width, height=height,
                     tx=grid.cx[confident].astype(np.float64), ty=grid.cy[confident].astype(np.float64),
                     mx=motion.mx[confident], my=motion.my[confident], depth=None,
                     timeline_cur=timelines.get(frame), timeline_prev=timelines.get(frame - 1))
    if current_depth is not None:
        pair.depth = tile_depth_samples(current_depth, grid, width, height)[confident]
    lattice.tiles = pair
    pair_id = len(run.moving_pairs)
    run.moving_pairs.append(pair)
    for resource, rg in rg_dumps.items():
        accumulator = run.accumulators[resource]
        accumulator.dumps += 1
        texels, finite = count_exact_values(rg, accumulator.exact)
        accumulator.texels += texels
        accumulator.non_finite_texels += texels - finite
        sampled = tile_centre_samples(rg, grid, width, height)[confident]
        accumulator.tiles.append((pair_id, pair.mx, pair.my, sampled[:, 0], sampled[:, 1]))


def finish_image_run(run: ImageRun, census: Census, depth_report: dict[str, Any], dumps: dict[str, Any], api: str, main_depth: int | None, is_d3d12: bool) -> dict[str, Any]:
    """Everything that follows from one audit image: fits, audits and that image's verdict."""
    moving_pairs, lattices, accumulators = run.moving_pairs, run.lattices, run.accumulators
    camera = run_camera_solve(moving_pairs, depth_report["reversed"]) if any(p.depth is not None for p in moving_pairs) else empty_camera_report(
        "no_depth" if moving_pairs else "no_moving_pairs", "no depth available" if moving_pairs else "no moving pairs to solve")
    noise_floor, noise_report = photometric_noise_floor(lattices)
    audit_solve_photometric(camera, lattices, noise_floor)
    matrices = analyze_matrices(lattices, len(moving_pairs), api, noise_floor)

    velocity_candidates = []
    for rid in sorted(accumulators):
        candidate, regression = analyze_velocity_candidate(accumulators[rid], len(moving_pairs))
        # A fit is judged on the pairs it was made from, so only one that passed its own checks may compete as a hypothesis.
        merge_photometric(candidate, photometric_audit(rid, accumulators[rid], regression if candidate["passed"] else None, lattices, noise_floor))
        velocity_candidates.append(candidate)
    velocity_candidates.sort(key=lambda c: (not c["passed"], c["photometric"]["ratio_median"] if c["photometric"]["ratio_median"] is not None else 1e9, c["resource"]))
    add_candidate_structure(velocity_candidates, census, main_depth, is_d3d12)

    # A pair proves real motion if the block matcher saw it, or if an accepted prediction explained the image on it.
    proven = {(e["burst"], e["pair"]) for e in run.pair_entries if e["state"] == "moving"}
    block_moving = len(proven)
    for candidate in velocity_candidates:
        won = candidate.pop("_won_pairs", [])
        if candidate["passed"]:
            proven.update(tuple(key) for key in won)
    if matrices["accepted"]:
        proven.update(tuple(key) for key in matrices["_won_pairs"])
    matrices.pop("_won_pairs", None)
    states = run.states
    pairs_report = {"total": len(run.pair_entries), "moving": states["moving"], "still": states["still"], "low_texture": states["low_texture"],
                    "unusable": states["unusable"], "photometric_only": len(proven) - block_moving, "real_motion": len(proven), "detail": run.pair_entries}
    depth_view = dict(depth_report)
    depth_view["motion_evidence"] = camera["depth_evidence"]["state"]
    verdict = decide(depth_view, velocity_candidates, matrices, camera, pairs_report, dumps, api)
    return {"audit_image": run.name, "pairs": pairs_report, "photometric_noise": noise_report, "velocity": {"candidates": velocity_candidates, "best": velocity_candidates[0]["resource"] if velocity_candidates and velocity_candidates[0]["passed"] else None},
            "matrices": matrices, "camera_solve": camera, "verdict": verdict}


def build_depth_report(stats: DepthStats, main_depth: int | None, source: str | None, audit: DumpAudit, census: Census,
                       pairs: list[PairLattice], is_d3d12: bool) -> dict[str, Any]:
    refs = [ref for ref in audit.refs if ref.kind == "depth" and ref.resource == main_depth]
    states = Counter(ref.status for ref in refs)
    skipped = audit.skipped_resources.get(main_depth, Counter()) if main_depth is not None else Counter()
    reversed_flag, evidence = detect_reversed(stats)
    comparison: dict[str, Any]
    if is_d3d12:
        comparison = {"available": False, "reason": "not applicable on D3D12: main depth has no present dump"}
    elif stats.compared_frames == 0:
        comparison = {"available": False, "reason": "no frame has both a first_read and a present dump"}
    else:
        changed = median_or(stats.changed_shares)
        comparison = {"available": True, "reason": "", "frames_compared": stats.compared_frames, "frames_differing": stats.differing_frames,
                      "changed_share_median": changed, "changed_share_max": max(stats.changed_shares) if stats.changed_shares else 0.0,
                      "mean_abs_change_median": median_or(stats.mean_changes), "max_abs_change": stats.max_change,
                      "copy_late_risk": changed > DEPTH_LATE_RISK_SHARE}
    aspect_match: bool | None = None
    if stats.dump_w and stats.dump_h and pairs:
        depth_aspect = stats.dump_w / stats.dump_h
        luma_aspect = pairs[0].width / pairs[0].height
        aspect_match = abs(depth_aspect - luma_aspect) <= DEPTH_ASPECT_TOLERANCE * luma_aspect
    reasons: list[str] = []
    if main_depth is None:
        status = "missing"
        reasons.append("no depth target named by the stats and no depth dumps")
    elif not refs and skipped:
        status = "skipped"
        reasons.append("main depth captures were skipped: " + ", ".join(f"{name} x{count}" for name, count in sorted(skipped.items())))
    elif not refs:
        status = "missing"
        reasons.append("the main depth target has no dumps")
    elif states["ok"] == 0:
        status = "corrupt"
        reasons.append(f"none of the {len(refs)} main depth dumps could be read")
    elif stats.dumps == 0 or share(stats.usable_dumps, stats.dumps) < DEPTH_VALID_DUMP_SHARE:
        status = "invalid"
        reasons.append(f"{stats.usable_dumps} of {stats.dumps} main depth dumps look like depth "
                       f"({stats.constant_dumps} constant, {stats.non_finite_dumps} non-finite)")
    elif aspect_match is False:
        status = "invalid"
        reasons.append(f"main depth is {stats.dump_w}x{stats.dump_h}, a different shape from the image")
    else:
        status = "ok"
    return {
        "status": status,
        "resource": main_depth,
        "source": source,
        "dumps": {"total": len(refs), "ok": states["ok"], "missing": states["missing"], "corrupt": states["corrupt"],
                  "skipped": sum(skipped.values())},
        "dump_w": stats.dump_w, "dump_h": stats.dump_h, "src_w": stats.src_w, "src_h": stats.src_h, "src_format": stats.src_format,
        "aspect_match": aspect_match,
        "usable_dumps": stats.usable_dumps, "constant_dumps": stats.constant_dumps, "non_finite_dumps": stats.non_finite_dumps,
        "first_read_vs_present": comparison,
        "reversed": reversed_flag,
        "reversed_evidence": evidence,
        "motion_evidence": "untested",
        "depth_ok": status == "ok",
        "reasons": reasons,
    }


def resource_structure(census: Census, main_depth: int | None, is_d3d12: bool, resources: list[int]) -> dict[int, dict[str, Any]]:
    """Where each resource sits in the frame: a motion or scene-colour target is written by a depth-bound geometry pass, then read."""
    table: dict[int, dict[str, Any]] = {rid: {"writer_draws_max": 0, "written_with_main_depth": False, "passes_reading": None if is_d3d12 else 0} for rid in resources}
    for timeline in census.timelines:
        passes = timeline.get("passes")
        for item in passes if isinstance(passes, list) else []:
            if not isinstance(item, dict):
                continue
            draws = int_field(item, "draws", 0) or 0
            dsv = int_field(item, "dsv", 0)
            for rid in id_list(item.get("rtv")):
                entry = table.get(rid)
                if entry is not None:
                    entry["writer_draws_max"] = max(entry["writer_draws_max"], draws)
                    if main_depth is not None and dsv == main_depth and draws > 0:
                        entry["written_with_main_depth"] = True
            if not is_d3d12:
                for rid in set(slot_ids(item.get("psrv")) + slot_ids(item.get("csrv"))):
                    entry = table.get(rid)
                    if entry is not None:
                        entry["passes_reading"] += 1
    return table


def add_candidate_structure(candidates: list[dict[str, Any]], census: Census, main_depth: int | None, is_d3d12: bool) -> None:
    table = resource_structure(census, main_depth, is_d3d12, [c["resource"] for c in candidates])
    for candidate in candidates:
        candidate["structure"] = table[candidate["resource"]]


def scene_log_luminance(rg: np.ndarray) -> np.ndarray:
    """Log luminance from the two dumped channels of an HDR colour target."""
    red = np.nan_to_num(rg[..., 0], nan=0.0, posinf=0.0, neginf=0.0)
    green = np.nan_to_num(rg[..., 1], nan=0.0, posinf=0.0, neginf=0.0)
    return np.log1p(0.3 * np.maximum(red, 0.0) + 0.6 * np.maximum(green, 0.0))


def normalized_scene_pair(current: np.ndarray, previous: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Both frames' log luminance on one 0..255 scale, so the 8-bit thresholds mean the same as on the final luma."""
    a, b = scene_log_luminance(current), scene_log_luminance(previous)
    low, high = (float(x) for x in np.percentile(np.concatenate([a[::4, ::4].ravel(), b[::4, ::4].ravel()]), [0.5, 99.5]))
    span = max(high - low, SCENE_MIN_LOG_SPAN)
    return ((np.clip((a - low) / span, 0.0, 1.0) * 255.0).astype(np.float32), (np.clip((b - low) / span, 0.0, 1.0) * 255.0).astype(np.float32))


def inspect_scene_dump(rg: np.ndarray) -> dict[str, float]:
    """Whether one dump looks like a picture: spatial detail, not flat, not signed like a vector field."""
    finite = np.isfinite(rg).all(-1)
    values = rg[finite]
    if not values.size:
        return {"negative_share": 1.0, "top_value_share": 1.0, "flat_share": 1.0, "detail": 0.0, "channel_correlation": 0.0}
    negative = float((values < 0.0).any(-1).mean())
    sample = (values[:: max(1, values.shape[0] // 40000)] + 0.0).astype("<f4")
    bits = sample.view("<u4")
    keys = (bits[:, 0].astype(np.uint64) << np.uint64(32)) | bits[:, 1].astype(np.uint64)
    top = float(np.unique(keys, return_counts=True)[1].max()) / keys.size
    image, _ = normalized_scene_pair(rg, rg)
    flat = float(np.mean(np.abs(image - np.median(image)) <= SCENE_FLAT_BAND))
    detail = float(np.mean(np.abs(np.diff(image, axis=1)))) + float(np.mean(np.abs(np.diff(image, axis=0))))
    deviation_r, deviation_g = float(np.std(sample[:, 0])), float(np.std(sample[:, 1]))
    correlation = float(np.corrcoef(sample[:, 0], sample[:, 1])[0, 1]) if deviation_r > 0.0 and deviation_g > 0.0 else 0.0
    return {"negative_share": negative, "top_value_share": top, "flat_share": flat, "detail": detail, "channel_correlation": correlation if math.isfinite(correlation) else 0.0}


def choose_scene_colour(census: Census, audit: DumpAudit, by_frame: dict[tuple[int, int], list[DumpRef]], main_depth: int | None, is_d3d12: bool) -> dict[str, Any]:
    """Picks the HDR target read before TAA, tone mapping, motion blur and UI as the audit image, if one qualifies."""
    luma = Counter((r.w, r.h) for r in audit.refs if r.kind == "luma" and r.status == "ok")
    luma_size = sorted(luma.items(), key=lambda kv: (-kv[1], kv[0]))[0][0] if luma else None
    record = census.session if isinstance(census.session, dict) else {}
    backbuffer = record.get("backbuffer") if isinstance(record.get("backbuffer"), dict) else {}
    output = (int_field(backbuffer, "w"), int_field(backbuffer, "h"))
    refs = [r for r in audit.refs if r.kind == "rg" and r.src_format == SCENE_FORMAT and r.when == "first_read" and r.status == "ok"]
    resources = sorted({r.resource for r in refs})
    total_pairs = 2 * len(census.bursts)
    structure = resource_structure(census, main_depth, is_d3d12, resources)
    entries: list[dict[str, Any]] = []
    for resource in resources:
        own = sorted((r for r in refs if r.resource == resource), key=lambda r: (r.burst, r.index))
        at_output = all((r.w, r.h) == luma_size and (None in output or (r.src_w, r.src_h) == output) for r in own)
        frames = {(r.burst, r.index) for r in own}
        pairs_available = sum(1 for burst in census.bursts for index in (1, 2) if (burst, index) in frames and (burst, index - 1) in frames)
        pair_share = share(pairs_available, total_pairs)
        inspected = [inspect_scene_dump(p) for p in (read_dump_pixels(census.folder, own[int(i)]) for i in subsample(len(own), SCENE_SAMPLE_DUMPS)) if p is not None]
        stats = {k: median_or([s[k] for s in inspected], 1.0 if k != "detail" and k != "channel_correlation" else 0.0)
                 for k in ("negative_share", "top_value_share", "flat_share", "detail", "channel_correlation")}
        rejections: list[str] = []
        if not at_output:
            rejections.append("not at output resolution")
        if pair_share < SCENE_MIN_PAIR_SHARE:
            rejections.append(f"on both frames of only {pairs_available} of {total_pairs} pairs")
        if stats["top_value_share"] >= SCENE_MAX_EXACT_SHARE or stats["flat_share"] >= SCENE_MAX_FLAT_SHARE or stats["detail"] < SCENE_MIN_DETAIL:
            rejections.append("mostly flat")
        if stats["negative_share"] >= SCENE_MAX_NEGATIVE_SHARE or stats["channel_correlation"] < SCENE_MIN_CHANNEL_CORRELATION:
            rejections.append("looks like vectors, not colour")
        entries.append({"resource": resource, "pairs_available": pairs_available, "pair_share": pair_share, "at_output_resolution": at_output, **stats,
                        "written_with_main_depth": structure[resource]["written_with_main_depth"], "qualified": not rejections, "rejections": rejections})
    qualified = sorted((e for e in entries if e["qualified"]), key=lambda e: (not e["written_with_main_depth"], -e["pair_share"], -e["detail"], e["resource"]))
    if qualified:
        chosen = qualified[0]
        reason = (f"resource {chosen['resource']}: RGBA16F first_read target at output resolution on {chosen['pairs_available']} of {total_pairs} pairs, spatial detail {chosen['detail']:.1f}, "
                  f"{'written with the main depth bound' if chosen['written_with_main_depth'] else 'not seen written with the main depth bound'}")
        return {"chosen": "scene_colour", "resource": chosen["resource"], "reason": reason, "candidates": entries}
    reason = "no RGBA16F first_read target at output resolution with real spatial detail, so the audit image is the final luma"
    if entries:
        reason += "; rejected: " + "; ".join(f"resource {e['resource']}: {', '.join(e['rejections'])}" for e in entries)
    return {"chosen": "final_luma", "resource": None, "reason": reason, "candidates": entries}


def decide(depth: dict[str, Any], velocity: list[dict[str, Any]], matrices: dict[str, Any], camera: dict[str, Any], pairs: dict[str, Any],
           dumps: dict[str, Any], api: str) -> dict[str, Any]:
    moving = pairs["real_motion"]
    checks: dict[str, dict[str, Any]] = {}
    passing = [c for c in velocity if c["passed"]]
    full = [c for c in passing if c["marker_share"] < MARKER_MIN_SHARE and not c["markers"]]
    objects = [c for c in passing if c["markers"]]
    matrix_ok = bool(matrices.get("accepted"))
    matrix_detail = "a matrix predicted the motion" if matrix_ok else (matrices.get("note") or "no matrix predicted the motion")

    def describe(items: list[dict[str, Any]], fallback: str) -> str:
        return f"resource {items[0]['resource']}" if items else fallback

    velocity_failure = "; ".join(f"resource {c['resource']}: " + (", ".join(c["reasons"]) or c["status"]) for c in velocity[:3]) or "no velocity candidate was dumped"
    checks["2"] = {"name": SOURCE_NAMES[2], "passed": bool(full), "detail": describe(full, velocity_failure)}
    source3 = bool(objects) and matrix_ok
    detail3 = describe(objects, velocity_failure) if not objects or matrix_ok else f"resource {objects[0]['resource']} has 'no data' markers but {matrix_detail}"
    checks["3"] = {"name": SOURCE_NAMES[3], "passed": source3, "detail": detail3}
    checks["4"] = {"name": SOURCE_NAMES[4], "passed": matrix_ok, "detail": matrix_detail}
    checks["5"] = {"name": SOURCE_NAMES[5], "passed": bool(camera.get("accepted")),
                   "detail": "the camera solve explains the motion" if camera.get("accepted") else "; ".join(camera.get("reasons") or []) or "not solved"}

    best = next((number for number in (2, 3, 4, 5) if checks[str(number)]["passed"]), None)
    reasons: list[str] = []
    bad_dumps = dumps["missing"] + dumps["corrupt"] + dumps["invalid_record"]
    bad_share = share(bad_dumps, dumps["total"])
    if bad_dumps:
        reasons.append(f"{bad_dumps} of {dumps['total']} dumps are missing or corrupt")
    if moving < MIN_MOVING_FRAMES:
        overall = "inconclusive"
        best = None
        reasons.append(f"{moving} of {pairs['total']} frame pairs show real camera motion, needs {MIN_MOVING_FRAMES}")
    elif depth["status"] in ("missing", "skipped", "corrupt"):
        overall = "inconclusive"
        reasons.append("main depth: " + "; ".join(depth["reasons"]))
    elif not depth["depth_ok"]:
        overall = "no_go"
        reasons.append("main depth is not usable: " + "; ".join(depth["reasons"]))
    elif best is None:
        if bad_share > MAX_BAD_DUMP_SHARE:
            overall = "inconclusive"
            reasons.append("no source passed, but too much data is missing or corrupt to call that a failure")
        elif objects and matrices.get("frames_at_record_cap", 0) > 0:
            # The texture is proven and only its fill is missing, and a capped list cannot show that the camera is absent.
            overall = "inconclusive"
            reasons.append(f"velocity resource {objects[0]['resource']} is proven but has 'no data' markers, and the matrix list hit its per-frame cap on "
                           f"{matrices['frames_at_record_cap']} frames, so the camera that would fill them may simply not have been recorded")
        else:
            overall = "no_go"
            reasons.append("no motion source passed on real camera motion")
    elif depth["motion_evidence"] == "contradicted":
        overall = "inconclusive"
        reasons.append("the depth dumps look valid, but a solve that beats no motion gets worse with this depth than without it")
    else:
        overall = "go"
        reasons.append(f"source {best} ({SOURCE_NAMES[best]}): {checks[str(best)]['detail']}")
        if depth["motion_evidence"] == "untested":
            reasons.append("depth looks right but no pair had enough translation to prove it against the image")
    if overall != "go" and best is not None:
        reasons.append(f"source {best} ({SOURCE_NAMES[best]}) passed on its own")
    if best is None and objects and not matrix_ok:
        reasons.append(f"velocity resource {objects[0]['resource']} holds object motion with 'no data' markers, but no matrix fills them")
    if api == "d3d12" and matrices.get("records_total", 0) == 0:
        reasons.append("no matrices were captured; on D3D12 that only means none came through root constant-buffer views")
    return {"overall": overall, "source": best, "source_name": SOURCE_NAMES.get(best) if best else None, "depth_ok": bool(depth["depth_ok"]),
            "depth_motion_evidence": depth.get("motion_evidence", "untested"), "reasons": reasons, "source_checks": checks}


# ---------------------------------------------------------------------------------------------------------------------
# Output.
# ---------------------------------------------------------------------------------------------------------------------


def clean_for_json(value: Any, counter: Counter) -> Any:
    """Plain Python types, rounded for determinism. A non-finite value is counted and becomes null, never NaN."""
    if isinstance(value, dict):
        return {str(k): clean_for_json(v, counter) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [clean_for_json(v, counter) for v in value]
    if isinstance(value, (bool, np.bool_)):
        return bool(value)
    if isinstance(value, (int, np.integer)):
        return int(value)
    if isinstance(value, (float, np.floating)):
        number = float(value)
        if not math.isfinite(number):
            counter["non_finite"] += 1
            return None
        number = round(number, 6)
        return 0.0 if number == 0.0 else number
    if value is None or isinstance(value, str):
        return value
    return str(value)


def find_session_folders(path: Path) -> list[Path]:
    if (path / CENSUS_FILE).is_file():
        return [path]
    try:
        return sorted((p for p in path.iterdir() if p.is_dir() and (p / CENSUS_FILE).is_file()), key=lambda p: p.name)
    except OSError:
        return []


def analyze_folder(folder: Path) -> dict[str, Any]:
    """One session's report. A census that defeats every check above is reported, and the other sessions still run."""
    census = read_census(folder)
    try:
        return analyze_census(census)
    except (ArithmeticError, AttributeError, IndexError, KeyError, MemoryError, OSError, TypeError, ValueError, np.linalg.LinAlgError) as exc:
        return empty_report(census, "analysis_error", f"analysis failed on this data: {exc.__class__.__name__}: {exc}")


def build_report(folders: list[Path]) -> dict[str, Any]:
    sessions = [analyze_folder(folder) for folder in folders]
    tally = Counter(s["verdict"]["overall"] for s in sessions)
    raw = {
        "tool": "analyze_scenefeed_census",
        "report_version": REPORT_VERSION,
        "census_format_version": FORMAT_VERSION,
        "thresholds": thresholds_report(),
        "sessions": sessions,
        "summary": {"sessions": len(sessions), "go": tally["go"], "no_go": tally["no_go"], "inconclusive": tally["inconclusive"]},
    }
    counter: Counter = Counter()
    report = clean_for_json(raw, counter)
    report["non_finite_values_replaced"] = int(counter["non_finite"])
    return report


def format_number(value: Any, digits: int = 3) -> str:
    return f"{value:.{digits}f}" if isinstance(value, (int, float)) and not isinstance(value, bool) else "-"


def session_summary(session: dict[str, Any]) -> list[str]:
    info = session["session"]
    lines = [f"{session['folder']}  [{session['status']}]  exe={info.get('exe') or '?'} api={info.get('api')} engine={info.get('engine_hint') or '?'}"]
    verdict = session["verdict"]
    if session["status"] != "analyzed":
        lines.append(f"  verdict: {verdict['overall'].upper()}")
        lines.extend(f"    {reason}" for reason in verdict["reasons"])
        return lines
    dumps = session["dumps"]
    records = session["records"]
    pairs = session["pairs"]
    lines.append(f"  data: {dumps['ok']} dumps ok, {dumps['corrupt']} corrupt, {dumps['missing']} missing, {dumps['invalid_record']} invalid records, "
                 f"{dumps['skipped']} skipped; {records['bad_lines']} bad lines")
    source = session["image_source"]
    lines.append(f"  audit image: {source['chosen']}: {source['reason']}")
    mask = session["static_mask"]
    mask_text = f"{mask['share'] * 100.0:.1f}% of the screen" if mask["applied"] else f"not applied ({mask['reason']})"
    lines.append(f"  static content in the final luma: {mask_text}")
    lines.append(f"  motion: {pairs['moving']}/{pairs['total']} pairs moving by block match ({pairs['still']} still, {pairs['low_texture']} low texture, {pairs['unusable']} unusable), "
                 f"{pairs['real_motion']} with real motion including photometric proof")
    depth = session["depth"]
    orientation = {True: "reversed", False: "forward", None: "orientation unknown"}[depth["reversed"]]
    compare = depth["first_read_vs_present"]
    compare_text = (f"first_read vs present differ on {compare['changed_share_median'] * 100.0:.1f}% of texels" if compare.get("available")
                    else f"first_read vs present: {compare.get('reason')}")
    lines.append(f"  depth: resource {depth['resource']} {depth['status']}, {orientation}, proven by motion: {depth['motion_evidence']}; {compare_text}")
    candidates = session["velocity"]["candidates"]
    if candidates:
        for candidate in candidates[:3]:
            photometric = candidate["photometric"]
            marker = f", markers {[m['value'] for m in candidate['markers']]} on {candidate['marker_share'] * 100.0:.1f}%" if candidate["markers"] else ""
            winner = photometric["winner"]["label"] if photometric["winner"] else "no winner"
            regression = f"R2 {format_number(candidate['r2_inliers'])}" if candidate["r2_inliers"] is not None else "no regression"
            lines.append(f"  velocity: resource {candidate['resource']} {candidate['status']}: {winner}, photometric ratio {format_number(photometric['ratio_median'])}, "
                         f"won {photometric['pairs_won']}/{photometric['pairs_counted']}, {regression}{marker}")
            if candidate["reasons"]:
                lines.append(f"    {'; '.join(candidate['reasons'])}")
    else:
        lines.append("  velocity: no candidates dumped")
    matrices = session["matrices"]
    if matrices["best"]:
        top = matrices["best"][0]
        lines.append(f"  matrices: best {top['mode']}/{top['layout']}/{top['direction']}, rank {format_number(top['rank_median'], 0)}, photometric ratio {format_number(top['photometric_ratio_median'])}, "
                     f"won {top['pairs_won']}/{top['pairs_counted']}, {'accepted' if top['accepted'] else 'rejected'}")
    else:
        lines.append(f"  matrices: none testable ({matrices['records_total']} records)")
    camera = session["camera_solve"]
    solved_photometric = camera.get("photometric") or {}
    lines.append(f"  camera solve: {camera['status']}, hfov {format_number(camera['hfov_deg'], 1)}, error {format_number(camera['baseline_ratio'])} of baseline, "
                 f"photometric ratio {format_number(solved_photometric.get('ratio_median'))}, {camera['pairs_reverted_to_no_motion']} pairs worse than no motion, "
                 f"{'accepted' if camera['accepted'] else 'rejected'}")
    passes = session["passes"]
    blur = passes["blur"]
    blur_text = f"blur candidates {blur['candidates_total']} ({blur['unchecked_total']} unchecked)" if blur.get("available") else "blur candidates: not available on D3D12"
    uses = {True: "yes", False: "no", None: "not applicable"}[passes["uses_deferred_lists"]]
    lines.append(f"  passes: {format_number(passes['passes_per_frame_median'], 1)} per frame, deferred lists {uses}, MSAA on {passes['msaa']['frames_with_msaa_targets']} frames, {blur_text}")
    motion_source = f"source {verdict['source']} ({verdict['source_name']})" if verdict["source"] else "no source"
    lines.append(f"  verdict: {verdict['overall'].upper()}, {motion_source}, depth {'ok' if verdict['depth_ok'] else 'not ok'}")
    lines.extend(f"    {reason}" for reason in verdict["reasons"])
    comparison = session.get("final_luma_comparison")
    if comparison:
        other = comparison["pairs"]
        lines.append(f"  final luma for comparison: {other['moving']}/{other['total']} moving, {other['real_motion']} real motion, verdict {comparison['verdict']['overall']}")
    return lines


def run_analysis(folder_text: str, json_path: str | None) -> int:
    folder = Path(folder_text)
    if not folder.is_dir():
        print(f"error: {folder_text} is not a folder", file=sys.stderr)
        return 2
    folders = find_session_folders(folder)
    if not folders:
        print(f"error: no {CENSUS_FILE} in {folder_text} or its immediate subfolders", file=sys.stderr)
        return 2
    report = build_report(folders)
    if all(session["status"] in ("no_records", "analysis_error") for session in report["sessions"]):
        for session in report["sessions"]:
            print(f"error: {session['folder']}: {session['verdict']['reasons'][0]}", file=sys.stderr)
        return 2
    for session in report["sessions"]:
        for line in session_summary(session):
            print(line)
    text = json.dumps(report, sort_keys=True, indent=1, allow_nan=False) + "\n"
    if json_path:
        try:
            with open(json_path, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(text)
        except OSError as exc:
            print(f"error: cannot write {json_path}: {exc.__class__.__name__}", file=sys.stderr)
            return 2
    return 0


# ---------------------------------------------------------------------------------------------------------------------
# Self-test: synthetic censuses in the real file format, from a scene with a known camera and depth.
# ---------------------------------------------------------------------------------------------------------------------

SYNTH_MOVING_ID = 200
SYNTH_SKY_ID = 255
SYNTH_SKY_T = 1.0e5
SYNTH_NEAR = 0.1
SYNTH_FAR = 1000.0
SYNTH_RES_BACKBUFFER = 3
SYNTH_RES_COLOUR = 12
SYNTH_RES_DEPTH = 14
SYNTH_RES_VELOCITY = 20
SYNTH_RES_TAA = 30
SYNTH_RES_HISTORY = 31
SYNTH_RES_BLUR = 33
SYNTH_RES_SHADOW = 50
SYNTH_RES_ATLAS = 60
SYNTH_RES_SCENE = 70
SYNTH_RES_SCENE_VECTORS = 71
SYNTH_PS_TAA = 7
SYNTH_PS_BLUR = 8


def rot_x(a: float) -> np.ndarray:
    c, s = math.cos(a), math.sin(a)
    return np.array([[1.0, 0.0, 0.0], [0.0, c, -s], [0.0, s, c]])


def rot_y(a: float) -> np.ndarray:
    c, s = math.cos(a), math.sin(a)
    return np.array([[c, 0.0, s], [0.0, 1.0, 0.0], [-s, 0.0, c]])


def rot_z(a: float) -> np.ndarray:
    c, s = math.cos(a), math.sin(a)
    return np.array([[c, -s, 0.0], [s, c, 0.0], [0.0, 0.0, 1.0]])


@dataclass
class SynthCase:
    name: str
    seed: int = 7
    width: int = 960
    height: int = 540
    backbuffer: tuple[int, int] = (3840, 2160)
    hfov: float = 75.0
    reversed_depth: bool = False
    motion: str = "mixed"
    bursts: int = 9
    moving_object: bool = True
    api: str = "d3d11"
    anti_cheat_files: str = ""
    depth_src: tuple[int, int] = (1920, 1080)
    velocity: str | None = None
    velocity_format: int = 34
    velocity_src: tuple[int, int] = (1920, 1080)
    matrix: str | None = None
    decoys: bool = True
    depth_mode: str = "scene"
    present_depth: str = "same"  # same, late (partly overwritten after first_read) or none
    stats: bool = True
    shadow_decoy: bool = False
    deferred: bool = False
    msaa: bool = False
    depth_skipped: str = ""
    hud: bool = False
    blur: bool = False
    extra_velocities: tuple[str, ...] = ()
    hdr: str = ""  # An RGBA16F first_read target: clean, or flat_and_vectors (two that must both be refused).


@dataclass
class SynthFrame:
    luma: np.ndarray
    z: np.ndarray
    mv: np.ndarray
    obj: np.ndarray


@dataclass
class SynthBurst:
    frames: list
    view_proj: list  # Cameras for frames -1, 0, 1, 2, without the depth orientation applied.
    poses: list


class SynthWorld:
    """A walled room with boxes, ray-cast per texel, textured in world space so its true motion is known exactly."""

    def __init__(self, seed: int, width: int, height: int, hfov: float) -> None:
        self.width, self.height = width, height
        self.p00 = 1.0 / math.tan(math.radians(hfov) * 0.5)
        self.p11 = self.p00 * width / height
        rng = np.random.default_rng(seed)
        white = rng.normal(size=(1024, 1024))
        freq_x = np.fft.fftfreq(1024)[:, None]
        freq_y = np.fft.fftfreq(1024)[None, :]
        gaussian = np.exp(-2.0 * (math.pi * 1.6) ** 2 * (freq_x * freq_x + freq_y * freq_y))
        noise = np.real(np.fft.ifft2(np.fft.fft2(white) * gaussian))
        self.noise = (noise / noise.std()).astype(np.float32)
        self.room = (np.array([-18.0, -1.6, -18.0]), np.array([18.0, 5.0, 18.0]))
        self.boxes = []
        for index in range(8):
            angle = 2.0 * math.pi * (index + float(rng.uniform(0.0, 0.7))) / 8.0
            radius = float(rng.uniform(5.0, 12.0))
            half = np.array([float(rng.uniform(0.5, 1.2)), float(rng.uniform(0.5, 2.5)), float(rng.uniform(0.5, 1.2))])
            centre = np.array([radius * math.cos(angle), -1.6 + half[1], radius * math.sin(angle)])
            self.boxes.append((centre - half, centre + half, index + 1))
        columns = (np.arange(width) + 0.5) / width * 2.0 - 1.0
        rows = 1.0 - (np.arange(height) + 0.5) / height * 2.0
        grid_x, grid_y = np.meshgrid(columns, rows)
        self.directions = np.stack([grid_x / self.p00, grid_y / self.p11, np.ones_like(grid_x)], axis=-1)
        self.pixel_x, self.pixel_y = np.meshgrid(np.arange(width, dtype=np.float64), np.arange(height, dtype=np.float64))

    def sample_noise(self, u: np.ndarray, v: np.ndarray) -> np.ndarray:
        u0, v0 = np.floor(u).astype(np.int64), np.floor(v).astype(np.int64)
        fu, fv = u - u0, v - v0
        a = self.noise[v0 & 1023, u0 & 1023]
        b = self.noise[v0 & 1023, (u0 + 1) & 1023]
        c = self.noise[(v0 + 1) & 1023, u0 & 1023]
        d = self.noise[(v0 + 1) & 1023, (u0 + 1) & 1023]
        return (a * (1 - fu) + b * fu) * (1 - fv) + (c * (1 - fu) + d * fu) * fv

    def render(self, pose: tuple, previous_pose: tuple, moving: tuple | None, moving_delta: np.ndarray, rng: np.random.Generator) -> SynthFrame:
        centre, rotation = pose
        d = (self.directions[..., 0, None] * rotation[:, 0] + self.directions[..., 1, None] * rotation[:, 1]
             + self.directions[..., 2, None] * rotation[:, 2])
        d = np.where(d == 0.0, 1e-9, d)
        lower, upper = self.room
        t_low, t_high = (lower - centre) / d, (upper - centre) / d
        exits = np.maximum(t_low, t_high)
        best_t = exits.min(-1)
        best_axis = exits.argmin(-1)
        best_id = np.zeros(best_t.shape, dtype=np.uint8)
        sky = (best_axis == 1) & (d[..., 1] > 0.0)
        best_t[sky] = SYNTH_SKY_T
        best_id[sky] = SYNTH_SKY_ID
        boxes = list(self.boxes)
        if moving is not None:
            boxes.append((moving[0] - moving[1], moving[0] + moving[1], SYNTH_MOVING_ID))
        for box_low, box_high, ident in boxes:
            t_low, t_high = (box_low - centre) / d, (box_high - centre) / d
            enters = np.minimum(t_low, t_high)
            leaves = np.maximum(t_low, t_high)
            near, far = enters.max(-1), leaves.min(-1)
            hit = (far >= near) & (near > 0.05) & (near < best_t)
            best_t[hit] = near[hit]
            best_axis[hit] = enters.argmax(-1)[hit]
            best_id[hit] = ident
        points = centre + best_t[..., None] * d
        local = points.copy()
        moved_mask = best_id == SYNTH_MOVING_ID
        if moving is not None:
            local[moved_mask] -= moving[0]
        axis = best_axis[..., None]
        u = np.take_along_axis(local, (axis + 1) % 3, -1)[..., 0]
        v = np.take_along_axis(local, (axis + 2) % 3, -1)[..., 0]
        salt = best_id.astype(np.float64) * 37.3 + best_axis.astype(np.float64) * 11.1
        pattern = 0.62 * self.sample_noise(u * 8.0 + salt, v * 8.0 - salt * 0.5) + 0.38 * self.sample_noise(u * 27.0 + salt * 2.1, v * 27.0 + salt * 1.3)
        tone = 112.0 + (best_id.astype(np.float64) % 5.0) * 9.0
        luma = tone + 58.0 * pattern
        luma[best_id == SYNTH_SKY_ID] = 175.0 + 30.0 * (self.pixel_y[best_id == SYNTH_SKY_ID] / self.height)
        luma = np.clip(np.rint(luma + rng.normal(0.0, 0.8, luma.shape)), 0.0, 255.0).astype(np.uint8)

        previous_points = points.copy()
        previous_points[moved_mask] -= moving_delta
        previous_centre, previous_rotation = previous_pose
        relative = previous_points - previous_centre
        view_x, view_y = relative @ previous_rotation[:, 0], relative @ previous_rotation[:, 1]
        view_z = np.maximum(relative @ previous_rotation[:, 2], 1e-3)
        previous_x = (view_x * self.p00 / view_z + 1.0) * self.width * 0.5 - 0.5
        previous_y = (1.0 - view_y * self.p11 / view_z) * self.height * 0.5 - 0.5
        mv = np.stack([previous_x - self.pixel_x, previous_y - self.pixel_y], axis=-1).astype(np.float32)
        return SynthFrame(luma, best_t.astype(np.float32), mv, best_id)

    def view_proj(self, pose: tuple, reversed_depth: bool) -> np.ndarray:
        centre, rotation = pose
        view = np.eye(4)
        view[:3, :3] = rotation.T
        view[:3, 3] = -rotation.T @ centre
        a, b = synth_depth_terms(reversed_depth)
        projection = np.zeros((4, 4))
        projection[0, 0], projection[1, 1], projection[2, 2], projection[2, 3], projection[3, 2] = self.p00, self.p11, a, b, 1.0
        return projection @ view


def synth_depth_terms(reversed_depth: bool) -> tuple[float, float]:
    a = SYNTH_FAR / (SYNTH_FAR - SYNTH_NEAR)
    b = -SYNTH_NEAR * SYNTH_FAR / (SYNTH_FAR - SYNTH_NEAR)
    return (1.0 - a, -b) if reversed_depth else (a, b)


def synth_motion(mode: str, burst: int, rng: np.random.Generator) -> tuple[float, float, float, np.ndarray]:
    def signed(low: float, high: float) -> float:
        return float(rng.choice([-1.0, 1.0])) * float(rng.uniform(low, high))

    if mode == "partly":
        mode = "mixed" if burst < 3 else "still"
    if mode == "still":
        return 0.0, 0.0, 0.0, np.zeros(3)
    if mode == "translate":
        return (math.radians(signed(0.0, 0.06)), math.radians(signed(0.0, 0.03)), 0.0,
                np.array([signed(0.12, 0.3), signed(0.0, 0.03), signed(0.15, 0.35)]))
    if mode == "fast":
        return (math.radians(signed(3.5, 6.0)), math.radians(signed(0.0, 1.0)), 0.0,
                np.array([signed(0.0, 0.1), 0.0, signed(0.0, 0.1)]))
    if mode == "dolly":  # Mostly forward: radial flow a constant depth models well, so a wrong depth has to make it worse.
        return (math.radians(signed(0.0, 0.08)), math.radians(signed(0.0, 0.04)), 0.0,
                np.array([signed(0.0, 0.03), signed(0.0, 0.02), signed(0.3, 0.45)]))
    if mode == "walk_turn":  # Turning while walking: rotation carries most of the flow, depth carries the rest.
        return (math.radians(signed(0.8, 1.6)), math.radians(signed(0.0, 0.3)), 0.0,
                np.array([signed(0.15, 0.3), signed(0.0, 0.02), signed(0.2, 0.35)]))
    if mode == "tilt":  # Vertical camera motion of 30 to 70 texels, as in the third Subnautica capture.
        return (math.radians(signed(0.1, 0.5)), math.radians(signed(3.0, 6.0)), 0.0,
                np.array([signed(0.0, 0.05), signed(0.0, 0.05), signed(0.0, 0.05)]))
    return (math.radians(signed(0.6, 1.8)), math.radians(signed(0.0, 0.6)), math.radians(signed(0.0, 0.08)),
            np.array([signed(0.02, 0.2), signed(0.0, 0.04), signed(0.03, 0.25)]))


SYNTH_CACHE: dict[tuple, tuple[SynthWorld, list[SynthBurst]]] = {}


def synth_run(case: SynthCase) -> tuple[SynthWorld, list[SynthBurst]]:
    key = (case.seed, case.width, case.height, case.hfov, case.motion, case.bursts, case.moving_object)
    cached = SYNTH_CACHE.get(key)
    if cached is not None:
        return cached
    world = SynthWorld(case.seed, case.width, case.height, case.hfov)
    plan = np.random.default_rng(case.seed + 1000)
    grain = np.random.default_rng(case.seed + 2000)
    bursts = []
    for burst in range(case.bursts):
        yaw0, pitch0 = float(plan.uniform(0.0, 2.0 * math.pi)), math.radians(float(plan.uniform(-8.0, 8.0)))
        start_rotation = rot_y(yaw0) @ rot_x(pitch0)
        radius, heading = float(plan.uniform(0.0, 1.5)), float(plan.uniform(0.0, 2.0 * math.pi))
        start = np.array([radius * math.cos(heading), float(plan.uniform(-0.2, 0.2)), radius * math.sin(heading)])
        yaw, pitch, roll, travel = synth_motion(case.motion, burst, plan)
        offset = np.array([float(plan.uniform(-2.0, 2.0)), -0.3, 6.5])
        object_velocity = start_rotation @ np.array([float(plan.choice([-1.0, 1.0])) * float(plan.uniform(0.18, 0.4)), 0.0, float(plan.uniform(-0.05, 0.05))])

        def pose_at(i: int) -> tuple[np.ndarray, np.ndarray]:
            return start + i * (start_rotation @ travel), start_rotation @ rot_y(yaw * i) @ rot_x(pitch * i) @ rot_z(roll * i)

        poses = [pose_at(i) for i in range(-1, 3)]
        frames = []
        half_size = np.array([1.3, 1.3, 1.3])
        for i in range(3):
            moving = (start + start_rotation @ offset + i * object_velocity, half_size) if case.moving_object else None
            frames.append(world.render(poses[i + 1], poses[i], moving, object_velocity, grain))
        bursts.append(SynthBurst(frames, [], poses))
    SYNTH_CACHE[key] = (world, bursts)
    return world, bursts


def synth_resample(values: np.ndarray, width: int, height: int) -> np.ndarray:
    source_h, source_w = values.shape[:2]
    if (source_w, source_h) == (width, height):
        return values
    ix = np.floor((np.arange(width) + 0.5) * source_w / width).astype(np.int64)
    iy = np.floor((np.arange(height) + 0.5) * source_h / height).astype(np.int64)
    return values[iy][:, ix]


def synth_write_dump(path: Path, kind: str, data: np.ndarray, src: tuple[int, int], src_format: int, decimation: int, pass_index: int, frame: int,
                     resource: int) -> None:
    height, width = data.shape[:2]
    header = DUMP_HEADER.pack(DUMP_MAGIC, KIND_CODES[kind], width, height, src[0], src[1], src_format, decimation, pass_index & 0xFFFFFFFF, frame, resource, 0)
    dtype = "<u1" if kind == "luma" else "<f4"
    with open(path, "wb") as handle:
        handle.write(header)
        handle.write(data.astype(dtype).tobytes())


def synth_dump_size(src: tuple[int, int]) -> tuple[int, int, int]:
    decimation = max(1, src[0] // 960)
    return src[0] // decimation, src[1] // decimation, decimation


def synth_depth(case: SynthCase, world: SynthWorld, frame: SynthFrame, garbage_seed: int) -> np.ndarray:
    a, b = synth_depth_terms(case.reversed_depth)
    if case.depth_mode == "constant":
        return np.full(frame.z.shape, 0.5, dtype=np.float32)
    if case.depth_mode in ("garbage", "garbage_wide"):
        rows = np.arange(world.height, dtype=np.float64) * 0.05 + garbage_seed * 17.0
        columns = np.arange(world.width, dtype=np.float64) * 0.05 + garbage_seed * 5.0
        grid_u, grid_v = np.meshgrid(columns, rows)
        pattern = world.sample_noise(grid_u, grid_v)
        if case.depth_mode == "garbage_wide":
            return np.clip(0.5 + 0.2 * pattern, 0.02, 0.98).astype(np.float32)
        return np.clip(0.93 + 0.02 * pattern, 0.0, 1.0).astype(np.float32)
    depth = a + b / np.maximum(frame.z.astype(np.float64), SYNTH_NEAR)
    depth[frame.obj == SYNTH_SKY_ID] = 0.0 if case.reversed_depth else 1.0
    return depth.astype(np.float32)


def synth_velocity(kind: str | None, case: SynthCase, world: SynthWorld, frame: SynthFrame, garbage_seed: int, other: SynthFrame) -> np.ndarray:
    width, height = world.width, world.height
    mvx, mvy = frame.mv[..., 0].astype(np.float64), frame.mv[..., 1].astype(np.float64)
    uvx, uvy = mvx / width, mvy / height
    if kind == "pixels":
        rg = np.stack([mvx * case.velocity_src[0] / width, mvy * case.velocity_src[1] / height], axis=-1)
    elif kind == "uv_negative_x":
        rg = np.stack([-uvx, uvy], axis=-1)
    elif kind == "decoy_other_burst":  # Plausible values from a real camera, but not this frame's.
        rg = np.stack([other.mv[..., 0].astype(np.float64) / width, other.mv[..., 1].astype(np.float64) / height], axis=-1)
    elif kind == "wrong_axis":
        rg = np.stack([uvy, uvx], axis=-1)
    elif kind == "random_vectors":
        random_field = np.random.default_rng(garbage_seed * 131 + 5)
        rg = random_field.uniform(-0.03, 0.03, frame.mv.shape)
    elif kind == "biased":
        rg = np.stack([0.5 + uvx * 2.0, 0.5 + uvy * 2.0], axis=-1)
        rg = np.rint(np.clip(rg, 0.0, 1.0) * 65535.0) / 65535.0
    elif kind == "sqrt":
        rg = np.stack([0.5 + 0.25 * signed_power(uvx, 0.5), 0.5 + 0.25 * signed_power(uvy, 0.5)], axis=-1)
        rg = np.rint(np.clip(rg, 0.0, 1.0) * 65535.0) / 65535.0
    elif kind == "ue_zero":
        rg = np.zeros(frame.mv.shape, dtype=np.float64)
        moved = frame.obj == SYNTH_MOVING_ID
        rg[moved, 0] = 2.0 * uvx[moved]
        rg[moved, 1] = -2.0 * uvy[moved]
    elif kind == "witcher_22":
        rg = np.stack([uvx, uvy], axis=-1)
        no_data = (frame.obj == 0) | (frame.obj == SYNTH_SKY_ID)
        rg[no_data] = 2.0
    elif kind == "garbage":
        grid_u, grid_v = np.meshgrid(np.arange(width) * 0.13 + garbage_seed * 3.0, np.arange(height) * 0.13 + garbage_seed * 7.0)
        rg = np.stack([world.sample_noise(grid_u, grid_v) * 0.01, world.sample_noise(grid_v, grid_u) * 0.01], axis=-1)
    else:
        raise AssertionError(f"unknown synthetic velocity {kind}")
    return rg.astype(np.float32)


def synth_hud(world: SynthWorld, seed: int) -> tuple[np.ndarray, np.ndarray]:
    """Screen-fixed panels of high-contrast glyphs, one of them translucent: (alpha, luma)."""
    width, height = world.width, world.height
    alpha = np.zeros((height, width), dtype=np.float32)
    value = np.zeros((height, width), dtype=np.float32)
    rng = np.random.default_rng(seed + 77)
    panels = [(int(width * 0.34), 8, int(width * 0.32), 24, 1.0), (16, int(height * 0.86), 180, 60, 1.0),
              (int(width * 0.3), height - 52, int(width * 0.4), 44, 1.0), (int(width * 0.74), int(height * 0.62), int(width * 0.22), int(height * 0.36), 1.0),
              (16, 8, 120, 30, 0.88)]
    for x, y, panel_w, panel_h, opacity in panels:
        alpha[y:y + panel_h, x:x + panel_w] = opacity
        glyphs = rng.integers(0, 2, (panel_h // 3 + 1, panel_w // 3 + 1)) * 180.0 + 40.0
        value[y:y + panel_h, x:x + panel_w] = np.kron(glyphs, np.ones((3, 3)))[:panel_h, :panel_w]
    return alpha, value


def synth_smear(luma: np.ndarray, mv: np.ndarray) -> np.ndarray:
    """Motion blur: each texel averages the picture along its own motion over the frame."""
    height, width = luma.shape
    base = luma.astype(np.float32)
    grid_x, grid_y = np.meshgrid(np.arange(width, dtype=np.float32), np.arange(height, dtype=np.float32))
    total = np.zeros_like(base)
    samples = np.linspace(0.0, 1.0, 11, dtype=np.float32)
    for amount in samples:
        total += bilinear_sample(base, np.clip(grid_x + amount * mv[..., 0], 0.0, width - 1.0), np.clip(grid_y + amount * mv[..., 1], 0.0, height - 1.0))
    return total / samples.size


def synth_matrix_records(case: SynthCase, world: SynthWorld, burst: SynthBurst, index: int, rng: np.random.Generator) -> list[dict[str, Any]]:
    current = world.view_proj(burst.poses[index + 1], case.reversed_depth)
    previous = world.view_proj(burst.poses[index], case.reversed_depth)
    records: list[dict[str, Any]] = []

    def stored(matrix: np.ndarray, layout: str) -> list[float]:
        ordered = matrix if layout == "row" else matrix.T
        return [float(x) for x in np.asarray(ordered, dtype=np.float32).ravel()]

    if case.matrix in ("vp_row", "vp_col"):
        records.append({"buffer": 40, "offset": 64, "class": "viewproj", "m": stored(current, "row" if case.matrix == "vp_row" else "col")})
    if case.matrix == "vp_dynamic":  # Unity's dynamic buffers: the camera repeats, at a new (buffer, offset) every frame.
        for _ in range(6):
            records.append({"buffer": int(rng.integers(100, 4000)), "offset": 64 * int(rng.integers(0, 40)), "class": "viewproj", "m": stored(current, "col")})
    if case.matrix in ("clip_row", "clip_col"):
        clip_to_prev = previous @ np.linalg.inv(current)
        records.append({"buffer": 40, "offset": 128, "class": "near_identity", "m": stored(clip_to_prev, "row" if case.matrix == "clip_row" else "col")})
    if case.decoys:
        records.append({"buffer": 41, "offset": 0, "class": "near_identity", "m": stored(np.eye(4), "row")})
        projection = np.zeros((4, 4))
        a, b = synth_depth_terms(case.reversed_depth)
        projection[0, 0], projection[1, 1], projection[2, 2], projection[2, 3], projection[3, 2] = world.p00, world.p11, a, b, 1.0
        records.append({"buffer": 41, "offset": 64, "class": "perspective", "m": stored(projection, "col")})
        rigid = np.eye(4)
        rigid[:3, :3] = rot_y(float(rng.uniform(-3.0, 3.0)))
        records.append({"buffer": 41, "offset": 128, "class": "rigid", "m": stored(rigid, "col")})
        random_object = np.eye(4)
        random_object[:3, :3] = rot_y(float(rng.uniform(-3.0, 3.0))) @ rot_x(float(rng.uniform(-1.0, 1.0)))
        random_object[:3, 3] = rng.uniform(-20.0, 20.0, 3)
        records.append({"buffer": 42, "offset": 0, "class": "viewproj", "m": stored(current @ random_object, "col")})
    return records


def synth_timeline(case: SynthCase, world: SynthWorld, frame: int, burst_id: int, index: int, burst: SynthBurst | None, rng: np.random.Generator) -> dict[str, Any]:
    bb_w, bb_h = case.backbuffer
    render_w, render_h = case.depth_src
    samples = 4 if case.msaa else 1
    is_d3d12 = case.api == "d3d12"

    def resource(rid: int, w: int, h: int, fmt: int, count: int = 1, backbuffer: bool = False) -> dict[str, Any]:
        return {"id": rid, "w": w, "h": h, "format": fmt, "samples": count, "mips": 1, "bind": 40, "usage": 0, "backbuffer": backbuffer}

    def srv(*ids: int) -> list[list[int]]:
        return [] if is_d3d12 else [[slot, rid] for slot, rid in enumerate(ids)]

    resources = [resource(SYNTH_RES_BACKBUFFER, bb_w, bb_h, 28, 1, True), resource(SYNTH_RES_COLOUR, render_w, render_h, 10, samples),
                 resource(SYNTH_RES_DEPTH, render_w, render_h, 40, samples), resource(SYNTH_RES_VELOCITY, case.velocity_src[0], case.velocity_src[1], case.velocity_format),
                 resource(SYNTH_RES_TAA, render_w, render_h, 10), resource(SYNTH_RES_HISTORY, render_w, render_h, 10),
                 resource(SYNTH_RES_BLUR, render_w, render_h, 10), resource(SYNTH_RES_ATLAS, 1024, 1024, 28)]

    def render_pass(i: int, rtv: list[int], dsv: int, draws: int, ps: int, psrv: list[list[int]], fullscreen: bool, ops: list[dict[str, Any]], deferred: bool = False) -> dict[str, Any]:
        return {"i": i, "rtv": rtv, "dsv": dsv, "draws": draws, "dispatches": 0, "indices": draws * 3, "vs": 5, "ps": ps, "cs": -1, "psrv": psrv, "csrv": [],
                "uav": [], "fullscreen": fullscreen, "deferred": deferred and not is_d3d12, "ops": ops}

    if case.hdr:
        resources.append(resource(SYNTH_RES_SCENE, bb_w, bb_h, SCENE_FORMAT))
    geometry_targets = [SYNTH_RES_COLOUR, SYNTH_RES_VELOCITY] + ([SYNTH_RES_SCENE] if case.hdr else [])
    passes = [
        render_pass(0, geometry_targets, SYNTH_RES_DEPTH, 800, 6, [], False, [{"op": "clear_dsv", "dst": SYNTH_RES_DEPTH}, {"op": "clear_rtv", "dst": SYNTH_RES_COLOUR}], case.deferred),
        render_pass(1, [SYNTH_RES_TAA], -1, 1, SYNTH_PS_TAA, srv(SYNTH_RES_COLOUR, SYNTH_RES_HISTORY, SYNTH_RES_DEPTH, SYNTH_RES_VELOCITY), True, []),
        render_pass(2, [], -1, 0, -1, [], False, [{"op": "copy", "dst": SYNTH_RES_HISTORY, "src": SYNTH_RES_TAA}]),
        render_pass(3, [SYNTH_RES_BLUR], -1, 1, SYNTH_PS_BLUR, srv(SYNTH_RES_TAA, SYNTH_RES_DEPTH), True, []),
        render_pass(4, [SYNTH_RES_BACKBUFFER], -1, 1, 9, srv(SYNTH_RES_BLUR), True, []),
        render_pass(5, [SYNTH_RES_BACKBUFFER], -1, 60, 10, srv(SYNTH_RES_ATLAS), False, []),
    ]
    matrices = synth_matrix_records(case, world, burst, index, rng) if burst is not None else []
    return {"type": "timeline", "frame": frame, "burst": burst_id, "burst_index": index, "draws": 862, "dispatches": 12, "deferred_lists": 2 if case.deferred and not is_d3d12 else 0,
            "resources": resources, "passes": passes, "matrices": matrices}


def write_synth_census(root: Path, case: SynthCase) -> tuple[Path, dict[str, Any]]:
    world, bursts = synth_run(case)
    folder = root / f"census-{case.name}-20261109-203000-4242"
    folder.mkdir(parents=True)
    rng = np.random.default_rng(case.seed + 3000)
    bb_w, bb_h = case.backbuffer
    lines: list[dict[str, Any]] = [{
        "type": "session", "version": 1, "api": case.api, "exe": f"{case.name}.exe", "exe_path": f"C:\\Games\\{case.name}.exe", "pid": 4242, "time": "2026-11-09T20:30:00",
        "build": "1.8.0-scenefeed0", "engine_hint": "unknown", "anti_cheat_files": case.anti_cheat_files,
        "adapter": {"name": "Synthetic GPU", "vendor": 4318, "device": 9987, "luid": "00000000:0000C2F1"}, "feature_level": 45312, "device_flags": 0,
        "backbuffer": {"id": SYNTH_RES_BACKBUFFER, "w": bb_w, "h": bb_h, "format": 28, "samples": 1, "buffers": 2, "swap_effect": 3}}]
    marker_shares: list[float] = []
    luma_decimation = max(1, bb_w // world.width)
    depth_w, depth_h, depth_decimation = synth_dump_size(case.depth_src)
    velocity_w, velocity_h, velocity_decimation = synth_dump_size(case.velocity_src)
    hud_alpha, hud_value = synth_hud(world, case.seed)
    for burst_id, burst in enumerate(bursts):
        base = 1000 + burst_id * 90
        if burst_id % 3 == 0:
            lines.append(synth_timeline(case, world, base - 30, -1, -1, None, rng))
        for index, data in enumerate(burst.frames):
            frame = base + index
            lines.append(synth_timeline(case, world, frame, burst_id, index, burst, rng))
            dumps: list[dict[str, Any]] = []

            def add(kind: str, resource: int, when: str, array: np.ndarray, src: tuple[int, int], src_format: int, decimation: int, pass_index: int) -> None:
                name = f"b{burst_id:04d}-f{index}-{kind}-r{resource}-{when}.bin"
                synth_write_dump(folder / name, kind, array, src, src_format, decimation, pass_index, frame, resource)
                dumps.append({"file": name, "kind": kind, "resource": resource, "when": when, "w": array.shape[1], "h": array.shape[0], "src_w": src[0], "src_h": src[1],
                              "src_format": src_format, "decimation": decimation, "pass": pass_index})

            picture: np.ndarray = data.luma
            if case.blur:
                picture = synth_smear(picture, data.mv)
            if case.hud:
                picture = (1.0 - hud_alpha) * picture + hud_alpha * hud_value
            if case.blur or case.hud:
                picture = np.clip(np.rint(picture), 0.0, 255.0).astype(np.uint8)
            add("luma", SYNTH_RES_BACKBUFFER, "present", picture, case.backbuffer, 28, luma_decimation, -1)
            if case.hdr == "clean":  # The world before tone mapping, blur and UI, in linear light with a slight tint.
                linear = (data.luma.astype(np.float32) / 255.0) ** 2.2 * 4.0
                add("rg", SYNTH_RES_SCENE, "first_read", np.stack([linear * 1.1, linear * 0.9], axis=-1), case.backbuffer, SCENE_FORMAT, luma_decimation, 1)
            elif case.hdr == "flat_and_vectors":
                add("rg", SYNTH_RES_SCENE, "first_read", np.full(data.luma.shape + (2,), 0.5, dtype=np.float32), case.backbuffer, SCENE_FORMAT, luma_decimation, 1)
                signed_vectors = np.stack([data.mv[..., 0] / world.width, data.mv[..., 1] / world.height], axis=-1)
                add("rg", SYNTH_RES_SCENE_VECTORS, "first_read", signed_vectors, case.backbuffer, SCENE_FORMAT, luma_decimation, 1)
            depth = synth_depth(case, world, data, burst_id + 1)
            depth_dump = synth_resample(depth, depth_w, depth_h)
            if case.depth_skipped:
                dumps.append({"resource": SYNTH_RES_DEPTH, "skipped": case.depth_skipped})
            else:
                add("depth", SYNTH_RES_DEPTH, "first_read", depth_dump, case.depth_src, 40, depth_decimation, 1)
                if case.present_depth != "none" and case.api != "d3d12":
                    later = depth_dump.copy()
                    if case.present_depth == "late":
                        later[int(depth_h * 0.8):, :] = 0.25
                    add("depth", SYNTH_RES_DEPTH, "present", later, case.depth_src, 40, depth_decimation, -1)
            if case.shadow_decoy and burst_id == 0:
                add("depth", SYNTH_RES_SHADOW, "first_read", np.linspace(0.0, 1.0, 1024 * 1024, dtype=np.float32).reshape(1024, 1024), (1024, 1024), 40, 1, 0)
            other_frame = bursts[(burst_id + 1) % len(bursts)].frames[index]
            for offset, kind in enumerate(case.extra_velocities):
                decoy = synth_velocity(kind, case, world, data, burst_id + 1, other_frame)
                add("rg", SYNTH_RES_VELOCITY + 1 + offset, "first_read", synth_resample(decoy, velocity_w, velocity_h), case.velocity_src, 34, velocity_decimation, 1)
            if case.velocity is not None:
                velocity = synth_velocity(case.velocity, case, world, data, burst_id + 1, other_frame)
                add("rg", SYNTH_RES_VELOCITY, "first_read", synth_resample(velocity, velocity_w, velocity_h), case.velocity_src, case.velocity_format, velocity_decimation, 1)
                if case.velocity == "witcher_22" and index > 0:
                    marker_shares.append(float(((data.obj == 0) | (data.obj == SYNTH_SKY_ID)).mean()))
                if case.velocity == "ue_zero" and index > 0:
                    marker_shares.append(float((data.obj != SYNTH_MOVING_ID).mean()))
            lines.append({"type": "burst", "burst": burst_id, "index": index, "frame": frame, "dumps": dumps})
        if case.stats and burst_id % 3 == 2:
            lines.append({"type": "stats", "frame": base + 2, "t": 15.0 * (burst_id + 1), "fps": 59.8, "hook_calls_per_frame": 4200, "cost_us_per_frame": 38.5, "sampled_frames": 3 * (burst_id + 1),
                          "bursts": burst_id + 1, "deferred_lists_per_frame": 2.0 if case.deferred else 0.0, "main_depth": SYNTH_RES_DEPTH,
                          "velocity_candidates": [SYNTH_RES_VELOCITY] if case.velocity else []})
    with open(folder / CENSUS_FILE, "w", encoding="utf-8", newline="\n") as handle:
        for line in lines:
            handle.write(json.dumps(line) + "\n")
    return folder, {"marker_share": float(np.mean(marker_shares)) if marker_shares else 0.0, "hud_share": float(np.mean(hud_alpha > 0.0))}


class Checker:
    def __init__(self) -> None:
        self.failures: list[str] = []

    def ok(self, condition: Any, label: str) -> None:
        if not condition:
            self.failures.append(label)

    def near(self, actual: Any, expected: float, tolerance: float, label: str) -> None:
        if not isinstance(actual, (int, float)) or isinstance(actual, bool) or abs(float(actual) - expected) > tolerance:
            self.failures.append(f"{label}: got {actual}, expected {expected} +- {tolerance}")

    def equal(self, actual: Any, expected: Any, label: str) -> None:
        if actual != expected:
            self.failures.append(f"{label}: got {actual!r}, expected {expected!r}")


def st_integrity(report: dict[str, Any], chk: Checker) -> None:
    json.dumps(report, allow_nan=False)
    chk.equal(report["non_finite_values_replaced"], 0, "non-finite values in the report")
    for session in report["sessions"]:
        dumps = session["dumps"]
        chk.equal(dumps["ok"] + dumps["missing"] + dumps["corrupt"] + dumps["invalid_record"] + dumps["skipped"], dumps["total"], "dump counts add up")
        pairs = session["pairs"]
        chk.equal(pairs["moving"] + pairs["still"] + pairs["low_texture"] + pairs["unusable"], pairs["total"], "pair counts add up")
        chk.equal(len(pairs["detail"]), pairs["total"], "one detail row per pair")
        chk.equal(pairs["moving"] + pairs["photometric_only"], pairs["real_motion"], "real-motion pairs add up")
        chk.ok(pairs["real_motion"] <= pairs["total"], "no more real-motion pairs than pairs")
        chk.ok(0.0 <= session["static_share"] <= 1.0, "static share is a share")
        chk.ok(session["image_source"]["chosen"] in ("scene_colour", "final_luma") and session["image_source"]["reason"], "the audit image is named, with a reason")
        comparison = session["final_luma_comparison"]
        if comparison is not None:
            other = comparison["pairs"]
            chk.equal(other["moving"] + other["still"] + other["low_texture"] + other["unusable"], other["total"], "comparison pair counts add up")
        records = session["records"]
        chk.equal(sum(records[k] for k in ("blank_lines", "bad_lines", "session", "timeline", "burst", "stats", "refused", "unknown")), records["lines"], "record counts add up")


def st_analyze(folder: Path, chk: Checker) -> dict[str, Any]:
    report = build_report([folder])
    st_integrity(report, chk)
    return report["sessions"][0]


def st_verdict(session: dict[str, Any], chk: Checker, overall: str, source: int | None, depth_ok: bool) -> None:
    verdict = session["verdict"]
    detail = "; ".join(verdict["reasons"])
    chk.equal(verdict["overall"], overall, f"overall verdict ({detail})")
    chk.equal(verdict["source"], source, f"motion source ({detail})")
    chk.equal(verdict["depth_ok"], depth_ok, f"depth ok ({detail})")


def st_axis(chk: Checker, label: str, axis: dict[str, Any], scale: float, bias: float | None, power: float, scale_tolerance: float = 0.08) -> None:
    chk.near(axis["scale"], scale, abs(scale) * scale_tolerance, f"{label} scale")
    chk.equal(axis["sign"], 1 if scale > 0 else -1, f"{label} sign")
    chk.near(axis["power"], power, 0.26, f"{label} power")
    if bias is not None:
        chk.near(axis["bias"], bias, 0.02, f"{label} bias")


def st_velocity_candidate(session: dict[str, Any], chk: Checker) -> dict[str, Any]:
    for candidate in session["velocity"]["candidates"]:
        if candidate["resource"] == SYNTH_RES_VELOCITY:
            chk.ok(candidate["r2_inliers"] is not None and candidate["r2_inliers"] > 0.95, f"R-squared {candidate['r2_inliers']}")
            return candidate
    chk.ok(False, "velocity candidate was not analyzed")
    return {"x": {"scale": None, "sign": None, "power": None, "bias": None}, "y": {"scale": None, "sign": None, "power": None, "bias": None},
            "units": None, "encoding": None, "markers": [], "marker_share": 0.0, "scale_ratio_xy": None}


def st_blur(session: dict[str, Any], chk: Checker) -> None:
    blur = session["passes"]["blur"]
    chk.ok(blur["available"], "blur candidates should be available on D3D11")
    entries = {e["ps"]: e for e in blur["candidates"]}
    chk.ok(SYNTH_PS_BLUR in entries and entries[SYNTH_PS_BLUR]["status"] == "candidate", "the blur pass is a candidate")
    chk.ok(SYNTH_PS_TAA in entries and entries[SYNTH_PS_TAA]["status"] == "history_reader", "TAA is excluded by its history read")
    chk.ok(blur["cannot_show"], "the limits of the timeline are stated")


def st_matrix(session: dict[str, Any], chk: Checker, buffer_id: int, offset: int, layout: str, direction: str) -> None:
    best = session["matrices"]["best"]
    chk.ok(best, "a matrix was kept")
    if best:
        top = best[0]
        chk.equal((top["buffer"], top["offset"], top["layout"], top["direction"]), (buffer_id, offset, layout, direction), "best matrix")
        chk.ok(top["accepted"], f"best matrix accepted ({top['reasons']})")
        chk.ok(top["photometric_ratio_median"] < 0.5, f"best matrix ratio {top['photometric_ratio_median']}")


def st_case_block_match(root: Path, chk: Checker) -> None:
    case = SynthCase("block_match", motion="fast", bursts=2)
    _, bursts = synth_run(case)
    errors: list[float] = []
    motion_sizes: list[float] = []
    for burst in bursts:
        for index in (1, 2):
            motion = measure_motion(burst.frames[index].luma, burst.frames[index - 1].luma)
            confident = motion.confidence >= CONF_MIN
            truth = tile_centre_samples(burst.frames[index].mv, motion.grid, case.width, case.height)
            errors.append(float(np.median(np.hypot(motion.mx[confident] - truth[confident, 0], motion.my[confident] - truth[confident, 1]))))
            motion_sizes.append(float(np.median(np.hypot(truth[confident, 0], truth[confident, 1]))))
            chk.ok(int(confident.sum()) > 600, f"confident tiles {int(confident.sum())}")
    chk.ok(max(errors) < 0.35, f"median tile error {max(errors):.3f} texels")
    chk.ok(max(motion_sizes) > 30.0, f"fast turn case reached {max(motion_sizes):.1f} texels")


def st_case_pixels(root: Path, chk: Checker) -> None:
    case = SynthCase("velocity_pixels", velocity="pixels", velocity_format=16)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    chk.equal(session["pairs"]["moving"], 18, "moving pairs")
    candidate = st_velocity_candidate(session, chk)
    st_axis(chk, "x", candidate["x"], 0.5, 0.0, 1.0)
    st_axis(chk, "y", candidate["y"], 0.5, 0.0, 1.0)
    chk.equal(candidate["units"], "pixels", "units")
    chk.near(candidate["x"]["scale_texture_pixels"], 1.0, 0.08, "scale in texture pixels")
    chk.equal(candidate["markers"], [], "no marker")
    chk.equal(session["depth"]["reversed"], False, "forward depth")
    chk.equal(session["depth"]["resource"], SYNTH_RES_DEPTH, "main depth")
    chk.equal(session["depth"]["source"], "stats", "main depth came from the stats")
    comparison = session["depth"]["first_read_vs_present"]
    chk.ok(comparison["available"] and comparison["frames_differing"] == 0 and not comparison["copy_late_risk"], "first_read matches present")
    st_blur(session, chk)
    chk.equal(session["passes"]["uses_deferred_lists"], False, "no deferred lists")
    chk.equal(session["camera_solve"]["depth_evidence"]["state"], "confirmed", "depth proven by motion")


def st_case_uv(root: Path, chk: Checker) -> None:
    case = SynthCase("velocity_uv_negative_x", velocity="uv_negative_x", velocity_src=(640, 360), depth_src=(640, 360), reversed_depth=True, present_depth="late", shadow_decoy=True, stats=False)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    candidate = st_velocity_candidate(session, chk)
    st_axis(chk, "x", candidate["x"], -960.0, 0.0, 1.0)
    st_axis(chk, "y", candidate["y"], 540.0, 0.0, 1.0)
    chk.equal(candidate["units"], "uv", "units")
    chk.near(candidate["scale_ratio_xy"], 960.0 / 540.0, 0.15, "X/Y scale ratio")
    chk.equal(session["depth"]["reversed"], True, "reversed depth")
    chk.equal(session["depth"]["resource"], SYNTH_RES_DEPTH, "main depth without stats")
    chk.equal(session["depth"]["source"], "dump_count", "main depth from the dump count")
    chk.equal(session["depth"]["dump_w"], 640, "depth dump at render size")
    comparison = session["depth"]["first_read_vs_present"]
    chk.ok(comparison["available"] and comparison["copy_late_risk"], "late depth change flagged")
    chk.near(comparison["changed_share_median"], 0.2, 0.03, "changed share")


def st_case_biased(root: Path, chk: Checker) -> None:
    case = SynthCase("velocity_biased_unsigned", velocity="biased", velocity_format=35)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    candidate = st_velocity_candidate(session, chk)
    st_axis(chk, "x", candidate["x"], 480.0, 0.5, 1.0)
    st_axis(chk, "y", candidate["y"], 270.0, 0.5, 1.0)
    chk.near(candidate["x"]["offset"], -240.0, 20.0, "x offset")
    chk.near(candidate["y"]["offset"], -135.0, 12.0, "y offset")
    chk.equal(candidate["units"], "uv", "units")
    chk.equal(candidate["encoding"], "linear", "encoding")


def st_case_sqrt(root: Path, chk: Checker) -> None:
    case = SynthCase("velocity_sqrt", velocity="sqrt", velocity_format=35, reversed_depth=True)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    candidate = st_velocity_candidate(session, chk)
    chk.equal(candidate["encoding"], "power", "a power term fits better")
    st_axis(chk, "x", candidate["x"], 15360.0, 0.5, 2.0, 0.15)
    st_axis(chk, "y", candidate["y"], 8640.0, 0.5, 2.0, 0.15)
    chk.ok(candidate["x"]["power_fit_gain"] < POWER_GAIN_MAX, "power gain")


def st_case_ue(root: Path, chk: Checker) -> None:
    case = SynthCase("unreal_zero_marker", velocity="ue_zero", matrix="clip_col")
    folder, truth = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 3, True)
    candidate = st_velocity_candidate(session, chk)
    st_axis(chk, "x", candidate["x"], 480.0, None, 1.0)
    st_axis(chk, "y", candidate["y"], -270.0, None, 1.0)
    chk.equal(len(candidate["markers"]), 1, "one marker")
    if candidate["markers"]:
        chk.equal(candidate["markers"][0]["value"], [0.0, 0.0], "marker value")
        chk.near(candidate["markers"][0]["share"], truth["marker_share"], 0.04, "marker share")
    st_matrix(session, chk, 40, 128, "col", "direct")
    chk.equal(session["matrices"]["best"][0]["mode"], "near_identity", "near-identity mode")


def st_case_witcher(root: Path, chk: Checker) -> None:
    case = SynthCase("witcher_marker", velocity="witcher_22", matrix="vp_row")
    folder, truth = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 3, True)
    candidate = st_velocity_candidate(session, chk)
    st_axis(chk, "x", candidate["x"], 960.0, None, 1.0)
    st_axis(chk, "y", candidate["y"], 540.0, None, 1.0)
    chk.equal(len(candidate["markers"]), 1, "one marker")
    if candidate["markers"]:
        chk.equal(candidate["markers"][0]["value"], [2.0, 2.0], "marker value")
        chk.near(candidate["markers"][0]["share"], truth["marker_share"], 0.04, "marker share")
    chk.equal(candidate["units"], "uv", "units")


def st_case_row(root: Path, chk: Checker) -> None:
    case = SynthCase("matrix_row_major", matrix="vp_row", reversed_depth=True)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 4, True)
    st_matrix(session, chk, 40, 64, "row", "inv(cur)*prev")
    chk.equal(session["velocity"]["candidates"], [], "no velocity candidates")


def st_case_col(root: Path, chk: Checker) -> None:
    case = SynthCase("matrix_col_major", matrix="vp_col")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 4, True)
    st_matrix(session, chk, 40, 64, "col", "inv(cur)*prev")


def st_case_solve(root: Path, chk: Checker) -> None:
    case = SynthCase("camera_solve_only", hfov=68.0)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 5, True)
    camera = session["camera_solve"]
    chk.near(camera["hfov_deg"], 68.0, 6.0, "solved field of view")
    chk.ok(camera["focal_well_determined"], "focal length determined")
    chk.ok(camera["baseline_ratio"] < 0.2, f"solve ratio {camera['baseline_ratio']}")
    chk.equal(camera["depth_evidence"]["state"], "confirmed", "depth proven by motion")
    chk.ok(not session["matrices"]["accepted"], "decoy matrices rejected")
    chk.ok(session["matrices"]["records_total"] > 0, "decoys were seen")
    first = root / "deterministic-a.json"
    second = root / "deterministic-b.json"
    with contextlib.redirect_stdout(io.StringIO()):
        chk.equal(main([str(folder), "--json", str(first)]), 0, "exit code")
        chk.equal(main([str(folder), "--json", str(second)]), 0, "exit code")
    chk.ok(first.read_bytes() == second.read_bytes(), "the JSON report is byte-identical across runs")
    parsed = json.loads(first.read_text(encoding="utf-8"), parse_constant=_reject_json_constant)
    chk.equal(parsed["thresholds"]["MIN_MOVING_FRAMES"], MIN_MOVING_FRAMES, "thresholds echoed")


def st_case_still(root: Path, chk: Checker) -> None:
    case = SynthCase("still_camera", motion="still", velocity="pixels", velocity_format=16, matrix="vp_col")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "inconclusive", None, True)
    chk.equal(session["pairs"]["moving"], 0, "no moving pairs")
    chk.equal(session["pairs"]["still"], session["pairs"]["total"], "all pairs still")


def st_case_few_moving(root: Path, chk: Checker) -> None:
    case = SynthCase("too_few_moving", motion="partly", velocity="pixels", velocity_format=16, matrix="vp_col")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "inconclusive", None, True)
    chk.equal(session["pairs"]["moving"], 6, "moving pairs")


def st_truncate(path: Path, size: int) -> None:
    data = path.read_bytes()
    path.write_bytes(data[:size])


def st_case_corrupt_partial(root: Path, chk: Checker) -> None:
    case = SynthCase("corrupt_partial", velocity="pixels", velocity_format=16, bursts=13)
    folder, _ = write_synth_census(root, case)
    st_truncate(folder / "b0000-f1-depth-r14-first_read.bin", 100)
    bad_magic = folder / "b0001-f0-luma-r3-present.bin"
    bad_magic.write_bytes(b"NOTADUMP" + bad_magic.read_bytes()[8:])
    huge = folder / "b0002-f2-rg-r20-first_read.bin"
    raw = bytearray(huge.read_bytes())
    raw[12:16] = struct.pack("<I", 0x7FFFFFFF)
    huge.write_bytes(bytes(raw))
    (folder / "b0003-f1-luma-r3-present.bin").unlink()
    st_truncate(folder / "b0004-f1-rg-r20-first_read.bin", 10)
    nan_depth = folder / "b0005-f1-depth-r14-first_read.bin"
    raw = bytearray(nan_depth.read_bytes())
    raw[64:] = struct.pack("<f", float("nan")) * ((len(raw) - 64) // 4)
    nan_depth.write_bytes(bytes(raw))
    census = folder / CENSUS_FILE
    text = census.read_text(encoding="utf-8").replace("b0006-f1-rg-r20-first_read.bin", "..\\\\..\\\\outside.bin")
    census.write_text("{not json\n" + text + '{"type":"burst","burst":', encoding="utf-8", newline="\n")
    session = st_analyze(folder, chk)
    dumps = session["dumps"]
    chk.ok(dumps["corrupt"] >= 4, f"corrupt dumps {dumps['corrupt']}")
    chk.ok(dumps["missing"] >= 1, f"missing dumps {dumps['missing']}")
    chk.ok(dumps["invalid_record"] >= 1, f"invalid records {dumps['invalid_record']}")
    chk.ok(any(p["reason"].startswith("truncated") for p in dumps["problems"]), "the truncation is reported")
    chk.ok(any(p["reason"] == "bad magic" for p in dumps["problems"]), "the bad magic is reported")
    chk.ok(session["records"]["bad_lines"] >= 2, f"bad lines {session['records']['bad_lines']}")
    chk.ok(session["pairs"]["unusable"] >= 2, f"unusable pairs {session['pairs']['unusable']}")
    chk.ok(session["depth"]["non_finite_dumps"] >= 1, "the NaN depth dump is reported")
    st_verdict(session, chk, "go", 2, True)
    chk.ok(any("missing or corrupt" in reason for reason in session["verdict"]["reasons"]), "the verdict mentions the bad data")


def st_case_corrupt_all(root: Path, chk: Checker) -> None:
    case = SynthCase("corrupt_all", velocity="pixels", velocity_format=16, bursts=3)
    folder, _ = write_synth_census(root, case)
    for path in sorted(folder.glob("*.bin")):
        st_truncate(path, 30)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "inconclusive", None, False)
    chk.equal(session["dumps"]["ok"], 0, "no dump usable")
    chk.equal(session["pairs"]["unusable"], session["pairs"]["total"], "all pairs unusable")
    chk.equal(session["depth"]["status"], "corrupt", "depth reported corrupt")


def st_case_refused(root: Path, chk: Checker) -> None:
    folder = root / "census-refused-20261109-203000-1"
    folder.mkdir()
    (folder / CENSUS_FILE).write_text('{"type":"refused","reason":"anti_cheat","detail":"EasyAntiCheat"}\n', encoding="utf-8")
    session = st_analyze(folder, chk)
    chk.equal(session["status"], "refused", "status")
    st_verdict(session, chk, "inconclusive", None, False)
    chk.ok("anti_cheat" in session["verdict"]["reasons"][0], "the refusal is reported")


def st_case_msaa(root: Path, chk: Checker) -> None:
    case = SynthCase("msaa_depth_skipped", msaa=True, deferred=True, velocity="pixels", velocity_format=16, depth_skipped="msaa")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "inconclusive", 2, False)
    chk.equal(session["depth"]["status"], "skipped", "depth reported skipped")
    chk.equal(session["dumps"]["skipped_reasons"], {"msaa": 27}, "skipped reasons")
    passes = session["passes"]
    chk.ok(passes["msaa"]["frames_with_msaa_targets"] > 0 and passes["msaa"]["max_samples"] == 4, "MSAA reported")
    chk.equal(passes["uses_deferred_lists"], True, "deferred lists reported")
    chk.ok(passes["passes_deferred"] > 0, "deferred passes counted")


def st_case_constant_depth(root: Path, chk: Checker) -> None:
    case = SynthCase("constant_depth", depth_mode="constant", velocity="pixels", velocity_format=16)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "no_go", 2, False)
    chk.equal(session["depth"]["status"], "invalid", "depth invalid")
    chk.ok(session["depth"]["constant_dumps"] > 0, "constant dumps counted")


def st_case_garbage(root: Path, chk: Checker) -> None:
    case = SynthCase("garbage_depth_velocity", seed=21, motion="translate", depth_mode="garbage", velocity="garbage")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    # These dumps look like depth, so depth_ok is true. No solve beats no motion on this pure translation, so nothing can
    # be said about the depth from motion ("untested"), and no source passes.
    st_verdict(session, chk, "no_go", None, True)
    chk.equal(session["depth"]["motion_evidence"], "untested", "a failing solve says nothing about depth")
    chk.ok(not session["velocity"]["candidates"][0]["passed"], "garbage velocity rejected")


def st_case_depth_contradicted(root: Path, chk: Checker) -> None:
    case = SynthCase("depth_contradicted_by_motion", motion="walk_turn", depth_mode="garbage_wide")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    # A depth buffer unrelated to the scene looks fine in its dumps, but cannot be allowed to carry the camera solve.
    evidence = session["camera_solve"]["depth_evidence"]
    chk.ok(evidence["testing_pairs"] >= DEPTH_MIN_TESTING_PAIRS, f"pairs tested depth ({evidence})")
    chk.equal(evidence["confirming_pairs"], 0, f"nothing confirms a wrong depth ({evidence})")
    chk.ok(session["depth"]["motion_evidence"] != "confirmed", f"evidence is not confirmed ({evidence})")
    chk.ok(not session["camera_solve"]["accepted"], "the solve is refused")
    st_verdict(session, chk, "no_go", None, True)
    # Worse with depth than without is a strong claim: here the anchored fit does badly because translation is forward.
    dolly = SynthCase("depth_contradicted_dolly", seed=31, motion="dolly", depth_mode="garbage_wide")
    dolly_folder, _ = write_synth_census(root, dolly)
    dolly_session = st_analyze(dolly_folder, chk)
    dolly_evidence = dolly_session["camera_solve"]["depth_evidence"]
    chk.equal(dolly_session["depth"]["motion_evidence"], "contradicted", f"depth contradicted by motion ({dolly_evidence})")
    st_verdict(dolly_session, chk, "no_go", None, True)


def st_photometric(session: dict[str, Any], chk: Checker, resource: int) -> dict[str, Any]:
    for candidate in session["velocity"]["candidates"]:
        if candidate["resource"] == resource:
            return candidate["photometric"]
    chk.ok(False, f"candidate {resource} was not audited")
    return {"winner": None, "ratio_median": None, "passed": False, "pairs_counted": 0, "pairs_won": 0, "win_share": None, "undetermined": []}


def st_case_hud(root: Path, chk: Checker) -> None:
    case = SynthCase("static_hud_overlay", velocity="pixels", velocity_format=16, hud=True)
    folder, truth = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    chk.ok(session["static_mask"]["applied"], f"static mask applied ({session['static_mask']['reason']})")
    census = read_census(folder)
    mask = compute_static_mask(census, audit_dumps(census)).static
    if mask is not None:
        world, _ = synth_run(case)
        alpha, _ = synth_hud(world, case.seed)
        hud = alpha > 0.0
        chk.ok(float(mask[hud].mean()) > 0.95, f"the mask covers the HUD: {float(mask[hud].mean()):.3f}")
        # The rest of the mask is flat sky, which genuinely barely changes: it must not spread over textured world.
        chk.ok(float(mask[~hud].mean()) < 0.1, f"the mask stays off the world: {float(mask[~hud].mean()):.3f}")
    chk.ok(session["static_share"] >= truth["hud_share"], f"static share {session['static_share']}")
    chk.equal(session["pairs"]["moving"], 18, "moving pairs")
    chk.ok(session["camera_solve"]["baseline_ratio"] < 0.25, f"solve ratio {session['camera_solve']['baseline_ratio']}")
    photometric = st_photometric(session, chk, SYNTH_RES_VELOCITY)
    chk.equal((photometric["winner"] or {}).get("units"), "pixels", "winning units")
    chk.ok(photometric["ratio_median"] is not None and photometric["ratio_median"] < 0.5, f"photometric ratio {photometric['ratio_median']}")
    lines = "\n".join(session_summary(session))
    chk.ok("static content in the final luma:" in lines, "the summary reports static content")


def st_case_blur(root: Path, chk: Checker) -> None:
    case = SynthCase("motion_blur_smear", motion="tilt", hud=True, blur=True, velocity="uv_negative_x")
    folder, truth = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    chk.ok(session["static_share"] >= truth["hud_share"], f"static share {session['static_share']}")
    chk.ok(session["pairs"]["real_motion"] >= MIN_MOVING_FRAMES, f"real-motion pairs {session['pairs']['real_motion']}")
    photometric = st_photometric(session, chk, SYNTH_RES_VELOCITY)
    winner = photometric["winner"] or {}
    chk.equal(winner.get("units"), "uv", "winning units")
    chk.equal(winner.get("sign_y"), 1, "winning Y sign")
    chk.ok(photometric["ratio_median"] is not None and photometric["ratio_median"] < 0.5, f"photometric ratio {photometric['ratio_median']}")
    chk.ok(photometric["pairs_won"] >= 16, f"pairs won {photometric['pairs_won']}")


def st_case_dynamic_matrices(root: Path, chk: Checker) -> None:
    case = SynthCase("dynamic_buffer_matrices", matrix="vp_dynamic")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 4, True)
    best = session["matrices"]["best"]
    chk.ok(best, "a matrix was kept")
    if best:
        top = best[0]
        chk.equal((top["mode"], top["layout"], top["direction"]), ("pair", "col", "inv(cur)*prev"), "best arrangement")
        chk.ok(top["accepted"], f"accepted ({top['reasons']})")
        chk.equal(top["rank_median"], 0.0, "the camera is the most repeated value")
        chk.ok(top["pairs_won"] >= 16, f"pairs won {top['pairs_won']}")


def st_case_decoy_textures(root: Path, chk: Checker) -> None:
    case = SynthCase("decoy_textures", velocity="uv_negative_x", extra_velocities=("decoy_other_burst", "wrong_axis", "random_vectors"))
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 2, True)
    chk.equal(session["velocity"]["best"], SYNTH_RES_VELOCITY, "the real texture is best")
    for offset, name in enumerate(case.extra_velocities):
        photometric = st_photometric(session, chk, SYNTH_RES_VELOCITY + 1 + offset)
        chk.ok(not photometric["passed"], f"{name} must be rejected, got {photometric['winner']} ratio {photometric['ratio_median']}")
        chk.ok(photometric["ratio_median"] is None or photometric["ratio_median"] > 0.9, f"{name} ratio {photometric['ratio_median']}")


def st_case_clean_hdr(root: Path, chk: Checker) -> None:
    case = SynthCase("clean_hdr_target", motion="tilt", hud=True, blur=True, velocity="uv_negative_x", hdr="clean", extra_velocities=("decoy_other_burst", "wrong_axis"))
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    source = session["image_source"]
    chk.equal(source["chosen"], "scene_colour", f"chosen image ({source['reason']})")
    chk.equal(source["resource"], SYNTH_RES_SCENE, "the HDR target was chosen")
    chk.ok(str(SYNTH_RES_SCENE) in source["reason"], "the reason names the resource")
    st_verdict(session, chk, "go", 2, True)
    chk.equal(session["pairs"]["moving"], 18, "every pair moves on the clean image")
    photometric = st_photometric(session, chk, SYNTH_RES_VELOCITY)
    winner = photometric["winner"] or {}
    chk.equal((winner.get("units"), winner.get("sign_y")), ("uv", 1), "winning hypothesis")
    chk.ok(photometric["ratio_median"] is not None and photometric["ratio_median"] < 0.5, f"photometric ratio {photometric['ratio_median']}")
    chk.ok(photometric["y_sign"] is not None and not photometric["y_sign"]["flips_between_pairs"], f"Y sign holds ({photometric['y_sign']})")
    chk.ok(photometric["frame_pairing"] is not None and not photometric["frame_pairing"]["off_by_one_suspected"], f"frame pairing ({photometric['frame_pairing']})")
    for offset, name in enumerate(case.extra_velocities):
        decoy = st_photometric(session, chk, SYNTH_RES_VELOCITY + 1 + offset)
        chk.ok(not decoy["passed"], f"{name} must be rejected, got {decoy['winner']} ratio {decoy['ratio_median']}")
    comparison = session["final_luma_comparison"]
    chk.ok(comparison is not None and comparison["audit_image"] == "final_luma", "the final-luma results are kept")
    if comparison is not None:
        chk.ok(comparison["pairs"]["moving"] <= session["pairs"]["moving"], f"final luma moving {comparison['pairs']['moving']}")
    chk.ok("final luma for comparison" in "\n".join(session_summary(session)), "the summary shows the comparison")


def st_case_flat_hdr(root: Path, chk: Checker) -> None:
    case = SynthCase("flat_hdr_falls_back", velocity="pixels", velocity_format=16, hdr="flat_and_vectors")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    source = session["image_source"]
    chk.equal(source["chosen"], "final_luma", f"chosen image ({source['reason']})")
    chk.equal(source["resource"], None, "no resource chosen")
    rejections = {c["resource"]: c["rejections"] for c in source["candidates"]}
    chk.ok("mostly flat" in rejections.get(SYNTH_RES_SCENE, []), f"flat target refused ({rejections})")
    chk.ok("looks like vectors, not colour" in rejections.get(SYNTH_RES_SCENE_VECTORS, []), f"vector target refused ({rejections})")
    chk.ok("final luma" in source["reason"], "the fallback is stated")
    chk.equal(session["final_luma_comparison"], None, "no comparison when the final luma is the audit image")
    st_verdict(session, chk, "go", 2, True)


def st_case_solve_guard(root: Path, chk: Checker) -> None:
    rng = np.random.default_rng(99)
    count = 1500
    moving = rng.random(count) < 0.3
    mx = rng.normal(0.0, 0.02, count)
    my = rng.normal(0.0, 0.02, count)
    mx[moving] = rng.uniform(-40.0, 40.0, int(moving.sum()))
    my[moving] = rng.uniform(-40.0, 40.0, int(moving.sum()))
    pair = PairTiles(0, 1, 0, 960, 540, rng.uniform(8.0, 952.0, count), rng.uniform(8.0, 532.0, count), mx, my, rng.uniform(0.0, 1.0, count), None, None)
    result = solve_camera_pair(pair, 700.0, SOLVE_REFINE_ITERATIONS, SOLVE_IRLS_ITERATIONS, True)
    chk.ok(result is not None, "solved")
    if result is not None:
        chk.ok(result.err <= result.base + 1e-9, f"a solve is never worse than no motion: {result.err} against {result.base}")


def st_case_translate_good(root: Path, chk: Checker) -> None:
    case = SynthCase("translate_with_real_depth", seed=21, motion="translate")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_verdict(session, chk, "go", 5, True)
    chk.equal(session["depth"]["motion_evidence"], "confirmed", "depth proven by motion")


def st_d3d12_common(session: dict[str, Any], chk: Checker) -> None:
    chk.equal(session["session"]["api"], "d3d12", "api")
    chk.equal(session["session"]["anti_cheat_files"], "start_protected_game.exe", "anti-cheat files are echoed")
    blur = session["passes"]["blur"]
    chk.equal(blur["available"], False, "blur is not available on D3D12")
    chk.equal(blur["candidates"], None, "no blur list on D3D12")
    chk.equal(blur["candidates_total"], None, "blur count is unknown, not zero")
    chk.ok("not available on D3D12" in blur["reason"], "the reason names D3D12")
    chk.equal(session["passes"]["uses_deferred_lists"], None, "deferred lists do not apply on D3D12")
    comparison = session["depth"]["first_read_vs_present"]
    chk.equal(comparison["available"], False, "no first_read vs present comparison on D3D12")
    chk.ok("not applicable on D3D12" in comparison["reason"], "the reason names D3D12")
    chk.equal(session["depth"]["dumps"]["total"], 27, "only first_read depth dumps")
    chk.equal(session["matrices"]["records_total"], 0, "no matrices captured")
    chk.ok("D3D12" in session["matrices"]["note"], "absent matrices are not evidence on D3D12")
    lines = "\n".join(session_summary(session))
    chk.ok("blur candidates: not available on D3D12" in lines, "the summary says blur is not available")


def st_case_d3d12_solve(root: Path, chk: Checker) -> None:
    case = SynthCase("d3d12_no_matrices_solve", api="d3d12", decoys=False, anti_cheat_files="start_protected_game.exe", present_depth="none", reversed_depth=True)
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_d3d12_common(session, chk)
    st_verdict(session, chk, "go", 5, True)
    chk.equal(session["depth"]["reversed"], True, "reversed depth")


def st_case_d3d12_velocity(root: Path, chk: Checker) -> None:
    case = SynthCase("d3d12_no_matrices_velocity", api="d3d12", decoys=False, anti_cheat_files="start_protected_game.exe", present_depth="none", velocity="uv_negative_x")
    folder, _ = write_synth_census(root, case)
    session = st_analyze(folder, chk)
    st_d3d12_common(session, chk)
    st_verdict(session, chk, "go", 2, True)
    candidate = st_velocity_candidate(session, chk)
    st_axis(chk, "x", candidate["x"], -960.0, 0.0, 1.0)
    st_axis(chk, "y", candidate["y"], 540.0, 0.0, 1.0)


def st_case_bad_input(root: Path, chk: Checker) -> None:
    empty = root / "empty-folder"
    empty.mkdir()
    blank = root / "census-blank"
    blank.mkdir()
    (blank / CENSUS_FILE).write_bytes(b"\xff\xfe garbage\n{broken\n")
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
        chk.equal(main([str(root / "does-not-exist")]), 2, "missing folder")
        chk.equal(main([str(empty)]), 2, "folder without a census")
        chk.equal(main([str(blank)]), 2, "census with no usable record")


SELF_TEST_CASES: list[tuple[str, Callable[[Path, Checker], None]]] = [
    ("block_match_accuracy", st_case_block_match),
    ("velocity_pixels", st_case_pixels),
    ("velocity_uv_negative_x", st_case_uv),
    ("velocity_biased_unsigned", st_case_biased),
    ("velocity_sqrt", st_case_sqrt),
    ("unreal_zero_marker", st_case_ue),
    ("witcher_2_2_marker", st_case_witcher),
    ("matrix_row_major", st_case_row),
    ("matrix_col_major", st_case_col),
    ("camera_solve_only", st_case_solve),
    ("translate_with_real_depth", st_case_translate_good),
    ("still_camera", st_case_still),
    ("too_few_moving", st_case_few_moving),
    ("corrupt_partial", st_case_corrupt_partial),
    ("corrupt_all", st_case_corrupt_all),
    ("refused", st_case_refused),
    ("msaa_depth_skipped", st_case_msaa),
    ("constant_depth", st_case_constant_depth),
    ("garbage_depth_and_velocity", st_case_garbage),
    ("depth_contradicted_by_motion", st_case_depth_contradicted),
    ("d3d12_no_matrices_solve", st_case_d3d12_solve),
    ("d3d12_no_matrices_velocity", st_case_d3d12_velocity),
    ("bad_input", st_case_bad_input),
    ("static_hud_overlay", st_case_hud),
    ("motion_blur_smear", st_case_blur),
    ("dynamic_buffer_matrices", st_case_dynamic_matrices),
    ("decoy_textures", st_case_decoy_textures),
    ("solve_never_worse_than_no_motion", st_case_solve_guard),
    ("clean_hdr_target", st_case_clean_hdr),
    ("flat_hdr_falls_back", st_case_flat_hdr),
]


def run_self_test(only: str | None) -> int:
    passed = 0
    failed = 0
    with tempfile.TemporaryDirectory(prefix="scenefeed-census-selftest-") as temporary:
        root = Path(temporary)
        for number, (name, case) in enumerate(SELF_TEST_CASES):
            if only and only not in name:
                continue
            case_root = root / f"case{number:02d}"
            case_root.mkdir()
            checker = Checker()
            try:
                case(case_root, checker)
            except Exception as exc:  # A crash is a failure of that case, and the rest still run.
                checker.failures.append(f"raised {exc.__class__.__name__}: {exc}")
            if checker.failures:
                failed += 1
                print(f"FAIL {name}")
                for failure in checker.failures:
                    print(f"     {failure}")
            else:
                passed += 1
                print(f"PASS {name}")
            sys.stdout.flush()
            shutil_remove(case_root)
    print(f"self-test summary: {passed + failed} cases, {passed} passed, {failed} failed")
    return 1 if failed else 0


def shutil_remove(path: Path) -> None:
    """Frees each case's dumps as it finishes; the temporary directory removes anything left."""
    for item in sorted(path.rglob("*"), reverse=True):
        try:
            if item.is_dir():
                item.rmdir()
            else:
                item.unlink()
        except OSError:
            pass


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="SceneFeed Step 0: go/no-go analysis of a census.")
    parser.add_argument("folder", nargs="?", help="a census-* folder, or a folder holding several")
    parser.add_argument("--json", metavar="OUT", help="write the deterministic JSON report here")
    parser.add_argument("--self-test", action="store_true", help="run the synthetic self-test")
    parser.add_argument("--self-test-only", metavar="TEXT", help="run only self-test cases whose name contains TEXT")
    args = parser.parse_args(argv)
    for stream in (sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            reconfigure(errors="backslashreplace")
    if args.self_test or args.self_test_only:
        return run_self_test(args.self_test_only)
    if not args.folder:
        parser.print_usage(sys.stderr)
        return 2
    return run_analysis(args.folder, args.json)


if __name__ == "__main__":
    sys.exit(main())
