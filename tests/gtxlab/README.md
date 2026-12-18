# GTXLab V0.8G verification

This branch builds on V0.8F at `39d7bbd`. Use the existing unsigned Windows x64 build workflow. Run `python3 tests/gtxlab/test_v08g.py` with a C++17 compiler to check both tile borders, equal-size motion coordinates, skipped application submissions, alternating strides, the 250 ms present gap and the two-second FSR idle threshold.

For an in-game comparison, keep resolution, output, sharpening, interpolation count, game settings and mods fixed. Repeat the same camera turn and menu exit. Compare real application intervals, GPU busy time and presentation delay separately. Count visible trails and any flicker on resuming gameplay. Do not treat display delay as click latency or SDK dispatch counts as presented frames.

New log entries include `GTXLab FSR active dimensions`, `GTXLab XeFG continuity reset` and `GTXLab FSR history reset after idle gap`. A dimension window with changes reports its last dimensions. A recovery reset may briefly discard temporal detail. The tests cover logic and addressing only. Run the game on the target GPU to measure performance and image quality.
