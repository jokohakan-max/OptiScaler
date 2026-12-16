# GTXLab Engine Accelerator v0.1c — diagnostic baseline
This branch adds an independent Windows CPU profiling tool; no Starfield executable, game settings, DLL, save, or OptiScaler code is modified. Based on GTXLab v0.8c for version tracking, not a replacement build.
## Run
Download Capture-Engine.ps1 and Start-Engine-Capture.cmd into the same folder. With Starfield closed, right-click the CMD and run as administrator. Launch Starfield normally after the ready message. The tool waits up to ten minutes for the process and begins recording automatically. If Windows blocks the downloaded PowerShell script, inspect it and use Properties > Unblock for that file only. Play normally. Capture ends after five minutes from detection (including loading) or when the game exits, whichever happens first. Ideally visit a merchant and return to gameplay. No Alt+Tab is needed. WPR and sampling have nonzero overhead; ETL saving and ZIP creation may briefly add disk/CPU activity after the capture window. Do not close the console before it finishes. A small ZIP appears under the report folder beside the launcher, together with a separate session folder containing the ETL; send that ZIP and retain the ETL locally. No data is uploaded automatically.
## Evidence
Process CSV: cumulative CPU time, working set, private bytes, thread count. Thread CSV: per-thread CPU time deltas and approximate percentage of one logical core. Top threads: summed sampled CPU time. WPR CPU.light records system-wide ETW CPU activity in memory mode if available. If the WPR start fails, CSV sampling continues and the script never stops an existing trace. The trace can be analyzed in Windows Performance Analyzer; filter CPU Usage (Sampled) and CPU Usage (Precise) if present to Starfield.exe, group by thread and stack, and export the relevant table as CSV. Without engine symbols, identify modules and relative addresses, not invented function names. Raw ETL can contain private system information; do not publish it.
## First hypotheses
1. Menu exit persistent slowdown: compare before/after hot thread CPU time and wait patterns with existing GTXLab FPS and GPU telemetry; correlate timestamp, keep resolution/upscaler/FG fixed.
2. Camera turns: compare CPU stack hotspots, render-thread waits, and asset streaming against GPU telemetry.
3. Only if a repeatable bottleneck is found, map candidate functions against version-specific SFSE/CommonLibSF data and test one guarded, reversible change at a time.
## Acceptance
Matched save/location/settings, frame generation off for base FPS, repeated A/B tests, report median FPS and 1% lows, no new crashes or visible regressions. No performance gain is claimed by v0.1c. No guessed binary offsets or blanket resource eviction.
## References
https://learn.microsoft.com/en-us/windows-hardware/test/wpt/wpr-command-line-options
https://learn.microsoft.com/en-us/troubleshoot/windows-server/support-tools/support-tools-xperf-wpa-wpr
https://github.com/Starfield-Reverse-Engineering/CommonLibSF
