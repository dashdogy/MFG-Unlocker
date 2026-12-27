"""Match the fixture's independent shader build to read-only data in the delivered PE."""
from hashlib import sha256
import json
from pathlib import Path
import struct
import sys


EXPECTED = set("""
    ComposeCS LumaCS AuditCS FitCS SolveCS JudgeCS DecideCS GameCameraCS CoarseCS FlowCS StayCS
    LayerVoteCS LayerTakeCS LayerCostCS LayerPickCS
    CameraCS DepthCS DepthMSCS VectorsCS CompareCS ScreenVS CleanPS RestorePS EnlargeVS EnlargePS InterfacePS SeedCS
    ShowVS ShowPS ShowDecodedPS StretchVS StretchPS EncodePS CopyCS ViewVS ViewPS
    MoverPrepareCS MoverJudgeCS MoverSeekCS MoverSpreadCS MoverSettleCS MoverTakeCS MoverFillCS MoverPickCS MoverTidyCS MoverApplyCS
""".split())


def read_only_sections(image: bytes):
    pe, = struct.unpack_from("<I", image, 60)
    signature, machine, count = struct.unpack_from("<4sHH", image, pe)
    if signature != b"PE\0\0" or machine != 0x8664:
        raise ValueError("Expected an x64 PE")
    optional, = struct.unpack_from("<H", image, pe + 20)
    for i in range(count):
        section = pe + 24 + optional + 40 * i
        virtual_size, _, size, offset = struct.unpack_from("<IIII", image, section + 8)
        flags, = struct.unpack_from("<I", image, section + 36)
        # Readable initialized data, neither writable nor executable. Ignore PE padding.
        if flags & 0xE0000040 == 0x40000040:
            yield image[offset:offset + min(virtual_size, size)]


def check(directory: Path, product: Path) -> None:
    programs = json.loads((directory / "manifest.json").read_text(encoding="ascii"))["programs"]
    if programs.keys() != EXPECTED:
        raise ValueError(f"Unexpected shader set: {programs.keys() ^ EXPECTED}")
    image = product.read_bytes()
    sections = list(read_only_sections(image))
    for name, info in programs.items():
        code = (directory / (name + ".cso")).read_bytes()
        if (not code.startswith(b"DXBC") or len(code) != info["bytes"]
                or sha256(code).hexdigest() != info["sha256"]):
            raise ValueError(f"Invalid fixture object {name}")
        if not any(code in section for section in sections):
            raise ValueError(f"{name} missing from read-only product data")
    if programs["DepthCS"]["sha256"] == programs["DepthMSCS"]["sha256"]:
        raise ValueError("Depth and multisampled depth require different programs")
    # Other parts of the DLL can still use D3DCompile. Check SceneFeed-specific markers.
    for marker in (b"rtxmfg_scenefeed_compose", b"void FitCS(", b"shader_fill", b"rtxmfg_scenefeed_live_depth",
                   b"rtxmfg_scenefeed_layer_view", b"rtxmfg_camera_only_motion", b"rtxmfg_scenefeed_stretch",
                   b"scenefeed_show", b"scenefeed_taa_constants", b"scenefeed_ngx", b"scene_layers\0"):
        if marker in image:
            raise ValueError(f"Runtime SceneFeed source or compiler marker remains: {marker!r}")
    print(f"SceneFeed: {len(programs)} embedded DXBC matches, distinct depth variants, no legacy compiler markers")
    print(f"FitCS {programs['FitCS']['sha256']}, product {sha256(image).hexdigest()}")


if __name__ == "__main__":
    check(Path(sys.argv[1]), Path(sys.argv[2]))
