# SSD Block Refresh

Offline raw-device scanner and selective LBA refresher for Linux and Windows PE.

## Range format

Ranges use `START:END` byte positions, relative to the start of the physical device. The start is included and the end is excluded; for example, `--range 1G:2G` scans from 1 GiB up to (but not including) 2 GiB. `--range 1G:` scans from 1 GiB to the device end, while `--range :2G` scans from the device start to 2 GiB (exclusive). `K`, `M`, and `G` suffixes use binary units (1K = 1024 bytes, 1M = 1024² bytes, 1G = 1024³ bytes). Specified positions must align to the device logical sector size. Multiple `--range` arguments are allowed.

## Safety model

The program scans selected ranges automatically and shows a scan progress bar. It then prints a histogram of successfully read chunks. The bin width starts at 20 ms and is reduced as needed, down to 1 ms, to produce at least 10 populated bins when the measured latencies allow it. If no `--range` is supplied, it prompts for one or more comma-separated `START:END` ranges. By default it asks for a latency threshold after scanning, then asks for `YES` before rewriting the qualifying chunks. With `--immediate-rewrite-ms N`, it instead warns and asks for `YES` after the ranges are entered, then rewrites each successfully read chunk slower than N ms as soon as it is detected during the scan, using the data already read into memory. The `--yes` (or `-y`) option skips confirmation prompts; in deferred mode it still prompts for the threshold. It also retries a failed chunk up to three times automatically before stopping. In the deferred mode, selected chunks are reread before writing. Both modes verify writes by reading the data back. Without `--yes`, a chunk failure pauses and asks whether to retry that same chunk; a successful retry continues with the next chunk. The program cannot restore data that the device cannot read. Always have a verified backup before running it.

Logs are off by default. `--log PATH` opts into a report on a different, writable medium; rewrite records include the failed write stage and OS error code. This first version does not resume interrupted operations. `--chunk-size SIZE` changes the read and histogram unit; it defaults to 1 MiB and must be a multiple of the device logical sector size. Sizes accept bytes or binary `K`, `M`, and `G` suffixes, for example `--chunk-size 256K`.

## Platform status

Linux uses direct block-device I/O and refuses mounted targets. Windows uses an unbuffered physical-drive handle and is intended to run from WinPE with the target disk offline. Verify the selected model, serial number, and capacity before proceeding.

## GitHub Actions builds

The `Build and Release` workflow can be started from the repository's **Actions** tab with **Run workflow**. It builds Linux x64 and Windows x64 binaries and stores them as downloadable workflow artifacts for 14 days. Manual build filenames include the short commit ID, for example `ssd-refresh-linux-x64-a1b2c3d` and `ssd-refresh-windows-x64-a1b2c3d.exe`. Publishing a GitHub Release automatically builds both binaries and attaches versioned filenames based on the release tag, for example `ssd-refresh-linux-x64-v1.0.0` and `ssd-refresh-windows-x64-v1.0.0.exe`.
