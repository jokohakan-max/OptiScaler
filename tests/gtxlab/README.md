# GTXLab V0.8G verification

This branch builds on V0.8F at `39d7bbd`. Use the existing unsigned Windows x64 build workflow. Run `python3 tests/gtxlab/test_v08g.py` with a C++17 compiler to check both tile borders, equal-size motion coordinates, skipped application submissions, alternating strides, the 250 ms present gap and the two-second FSR idle threshold.

For an in-game comparison, keep resolution, output, sharpening, interpolation count, game settings and mods fixed. Repeat the same camera turn and menu exit. Compare real application intervals, GPU busy time and presentation delay separately. Count visible trails and any flicker on resuming gameplay. Do not treat display delay as click latency or SDK dispatch counts as presented frames.

New log entries include `GTXLab FSR active dimensions`, `GTXLab XeFG continuity reset` and `GTXLab FSR history reset after idle gap`. A dimension window with changes reports its last dimensions. A recovery reset may briefly discard temporal detail. The tests cover logic and addressing only. Run the game on the target GPU to measure performance and image quality.

## V0.8I selective upstream update (2026-12-19 MYT)

Base: GTXLab V0.8H f4d79e7d809ad708dbd9bc86cf7d35fcc3d6842e.
Upstream snapshot: b5b4ec1cd2caf8c1549c94aae222e226a1cbfe4a (December 18 UTC).
A full three-way merge conflicts in 11 paths, so this branch selectively
backports independently applicable fixes. The ninth patch group includes:
702a235, 406632e, 7de5ff2, d8fdb43, ccf759b, d5d0bb9, b5199ad,
5237984, 8e62fa9. The optional status-display patch 0320f10 was evaluated
and excluded because it is cosmetic.

Preserve configuration, XeFG code (including 4X/3X live switch), FSR
feature dispatch, all sharpening shaders, GPU timing code and existing
telemetry. Do not change the user's installed INI or auxiliary binaries.
The corrected test harness includes V0.8H camera projection, camera cuts
and session-only multiplier switching in addition to the V0.8G checks.
The AMD memory leak and LFX2 fixes are conditional on those code paths;
no GTX 1650 FPS gain is asserted.

Remaining upstream changes, especially the FG/reprojection refactor,
removing ForceXeLL and Nvngx Combo, sharpen model changes and Vulkan
work, are intentionally deferred pending separate compatibility testing.
