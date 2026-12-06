# Verify a real RustDesk-relayed desktop in Moonlight (Windows x64)

A local animated fixture and a native RustDesk desktop connection are useful controls. Neither proves that the desktop in Moonlight came from the remote machine.

## Where the bytes go

The controlled PC runs the Sunshine capture child. RustDesk reads one encoded H.264 access unit at a time from its stdout, wraps it in an ordinary RustDesk video frame, and sends it on the authenticated desktop connection. On the controller, RustDesk extracts the encoded access unit before local decoding and writes it to the local Sunshine receiver. Moonlight negotiates a separate GameStream session with that receiver. Neither RustDesk endpoint forwards GameStream sockets or RTSP requests across the WAN.

The two local pipes use the same 16-byte record header: bytes 0–3 are ASCII `RDM1`, byte 4 is the type (1 for H.264, 2 reserved for stereo Opus), byte 5 contains only the video keyframe flag (bit 0), and bytes 6–7 are zero. Bytes 8–11 and 12–15 are the little-endian 32-bit payload length and relative source timestamp in milliseconds. The header precedes exactly that many payload bytes. Video is Annex B, up to 4 MiB per record. A decoder joining midstream must wait for SPS and PPS followed by an IDR in the same access unit. Do not treat the keyframe flag alone as proof. The video milestone does not demonstrate audio or input.

For the video-only trial, no local audio is synthesized and Moonlight input must not be injected into the controller desktop. A later audio producer must honor RustDesk's permission to send audio and provide already encoded stereo Opus at the duration negotiated by Moonlight. A 10 ms packet cannot be relabeled as 5 ms. Input travels in the opposite direction to video: translate Moonlight events into authorized RustDesk input for the selected remote display, not into calls to a local input device.

## Before the run

1. Record the RustDesk and Sunshine build revisions on **both** PCs and the Moonlight version. Stage portable packages separately from the installed services; check package hashes on the receiving PC. Keep the existing RustDesk IDs and rendezvous/relay configuration. Do not install a second listener or publish GameStream ports on the WAN.
2. Use a paired, dedicated portable Moonlight profile on the controller. Select 1280×720, 30 FPS, 8 Mbps, H.264 SDR, and windowed playback to match the fixed source. Do not open a full-screen fixture on the operator's desktop. Keep the receiver's pairing state on the controller only.
3. Prepare a local HTML page on the controlled PC with a large, easily distinguished counter. Open it on the interactive display actually being captured. Make it periodically reload from disk, with no HTTP server. A control channel independent of the stream (e.g. SSH) changes its displayed value. Do not copy this page to the controller.

### Role-specific launch settings

Pass these settings in the environment of the **test RustDesk processes only**. Do not set machine-wide environment variables or put credentials into a script. Use the same complete CI builds on both ends, including the packaged runtime files next to each executable.

| Process | Required settings |
| --- | --- |
| RustDesk on the controlled PC | `RUSTDESK_CAPTURE_PEER` is the controller's expected native ID. `RUSTDESK_CAPTURE_SUNSHINE` is the absolute local path to the capture-capable Sunshine executable. The server passes the authorized primary display to its child; don't start the capture executable as a separate host. |
| RustDesk on the controller | `RUSTDESK_LOOPBACK_INGEST_PEER` is the controlled PC's expected native ID. Set `RUSTDESK_LOOPBACK_INGEST_SUNSHINE` to the local Sunshine executable and `RUSTDESK_LOOPBACK_INGEST_STATE` to the existing paired receiver directory. Set `RUSTDESK_LOOPBACK_INGEST_PORT` to the paired host's base port (49000 in this trial) and `RUSTDESK_LOOPBACK_INGEST_DISPLAY` to the selected primary display index (default 0). |

Open the connection from the test RustDesk controller with `--connect <controlled-peer-id> --relay`. After authentication, verify that the local Sunshine child is running in ingest mode. Use the RustDesk developer launcher with `--loopback-gamestream stream <receiver-pid> <local-sunshine.exe> <dedicated-moonlight.exe> 49000 --confirm-isolated-profile`; the PID is the receiver's, **not** the remote producer's. Supplying the flag is appropriate only after actually checking the dedicated profile and closing other Moonlight instances.

## Keep a fallback way in

Use a separate management connection to the controlled PC for the duration of the test. Do not run two RustDesk servers advertising the same ID. On a machine with a Windows service, record its initial state and check that nobody else is connected before switching hosts. Stop the service only for the test window; do not uninstall it or change its startup type. Launch the test host in the non-elevated interactive user's session, verify it presents the expected ID, and restore the original service even if login or capture fails. Do not copy service credentials into the test package or pass passwords on the command line.

On the controller, verify that the session window belongs to the new RustDesk package: if a previous GUI handles the connection request, it can show a normal desktop without starting the ingest receiver. Request relay for the test connection and verify the route on that same session. Do not infer it from a prior successful connection.

## What counts as a pass

| Check | Required evidence |
| --- | --- |
| Real producer | Controlled PC runs the capture build in its interactive user session while the authorized RustDesk desktop session is active. Record process identity and start/exit, not credentials. |
| WAN route | The RustDesk controller reports an encrypted relay connection to the expected peer. A second unrelated RustDesk connection is not evidence that the observed media used that relay. |
| Local receiver | The loopback receiver runs in encoded-ingest mode, not fixture mode. Its PID owns the expected loopback endpoints; the player negotiates against that receiver. |
| Changing video | After Moonlight starts, change the marker twice on the controlled PC to two fresh, distinct values. Record the matching before/after values from the Moonlight **playback window**, plus timestamps. A single screenshot, title, requested frame rate, or decoding statistic is insufficient. |
| Input and audio | Report separately. For input, use the player to change a harmless visible control on the remote desktop (not the RustDesk window or SSH). For audio, play a short known signal remotely and verify reception from the Moonlight audio output. Audio-device initialization or a locally generated tone is not that proof. |
| Disconnect | End the RustDesk session and confirm the test capture and receiver exit and the loopback listeners disappear. Confirm the original RustDesk service remains available. |

### Passed: changing remote video over an authenticated relay (2026-12-06)

Windows x64 on both ends: RustDesk `104057a`, Sunshine `9c093a9` ([CI package](https://github.com/Kanademote/Sunshine-kanade/actions/runs/47617456840)), and official Moonlight VPlus 6.5.11 in windowed mode. The test used the original cloud ID. The server recorded a secure relay at 14:41:50 (UTC+8). The cloud Sunshine process (PID 15888) matched the tested SHA-256 `0E1E9D5EBC34201AE28B3300B6652C4B238DE69E7D98495911A1B1A44051ADDB`. The local ingest process (PID 50984) owned all three expected IPv4 loopback TCP listeners. Moonlight ran as PID 51360; all observations below are from its GameStream playback window, not its launcher or a RustDesk window.

| Remote change via independent SSH | Observed in the same Moonlight window (UTC+8) |
| --- | --- |
| Initial cloud page | 14:42:40 — READY |
| 14:43:04 — ALPHA-7462 | 14:43:23 — ALPHA-7462 |
| 14:43:50 — BRAVO-3198 | 14:44:11 — BRAVO-3198 |

Observation times are screenshot times, **not latency measurements**. This passes the changing H.264 desktop video test, not an FPS target, audio, input, or exhaustive auditing of all UDP destinations. On disconnect the local receiver and player exited, the three local listeners disappeared, the remote QA producer and test server exited, and the original RustDesk and SSH services were running. No passwords or firewall rules were changed.

### Hardware trial: Windows x64, RustDesk `104057a`, Sunshine `7429261`

The same RustDesk CI package (91 files matched by SHA-256) was staged on both PCs. The interactive test server retained the cloud PC’s original ID. After login, the controller received the capture capability and primary display index 0; its ingest child listened on `127.0.0.1` ports 48995, 49000, and 49021. The cloud capture child then exited with code 1 and RustDesk reported `early eof`. Reconnection replaced the ingest PID, so the verified launcher could not open the previous PID. **No Moonlight playback or remote marker change was observed.** The original cloud service and SSH were verified running after the trial, with no remaining test processes or local listeners.

### Follow-up: Sunshine `b7fc2d0` on the same cloud PC

In the authenticated relay trial the capture child exited naturally with code 15 three times. This code means the capture worker ended; it does not identify a DXGI error or show that RustDesk asked it to stop. The original RustDesk service was restored afterward.

A separate reader on the cloud PC then drained the same producer directly, discarding each payload. It received 37 complete H.264 access units, including 2 keyframes; the first complete unit arrived 4.036 s after probe startup and the final record's producer timestamp was 2593 ms. The pipe then closed with the same exit code 15, **before** the planned 20 s interval. The private relay transport and Moonlight were not in this data path. An ordinary RustDesk desktop connection was active to operate the test, so the result does not rule out contention from another capture application. These counts are not evidence of Moonlight playback.

The same binary and reader on the controller produced 611 complete units (11 keyframes), reaching the 20 s limit and stopping only because the test ended. Repeating the cloud test after disconnecting the ordinary RustDesk controller still ended naturally with code 15: 9 complete units, 1 keyframe, first unit at 3.839 s, last producer timestamp 862 ms. The original RustDesk and SSH services were running. The observed failure therefore does not require this controller's native video subscription.

With diagnostic build `152a3c4` and the ordinary RustDesk controller disconnected, the cloud reader received 40 complete units and 2 keyframes (last producer timestamp 2888 ms) before exit 15. The only terminal diagnostic was `RDM_DXGI_CAPTURE stage=release status=1`. In the selected DDX backend this is `IDXGIOutputDuplication::ReleaseFrame()` returning `DXGI_ERROR_ACCESS_LOST`. It identifies the duplication object that needs replacement, not the external cause of the loss.

### Recovery trial: Sunshine `1df273e` and RustDesk `104057a`

With the ordinary RustDesk controller disconnected, the same cloud reader reached its 20-second limit and was stopped by the operator, not by the encoder. It discarded 286 complete frames, verified SPS/PPS before IDR in all 15 flagged keyframes and observed no timestamp reversal (last PTS 20332 ms; largest inter-frame gap 517 ms). The producer reported four release-loss events within that interval. This establishes same-process recovery on the cloud PC, not uninterrupted 30 FPS.

In the subsequent authenticated relay session we verified the actual child executable matched the tested SHA-256. The capture child repeatedly exited with code 15; the receiver PID changed on reconnect. A verified receiver did launch the windowed player, but the observed Moonlight window was black. Neither remote marker change was confirmed. Do not infer a release loss on these attempts from generic exit code 15. The original service was restored after the trial.

With diagnostic build `363ebf7` installed, the actual cloud capture child matched the expected executable hash. In the authenticated relay session it exited twice with code **21** (14:18:30 and 14:18:35 local time): `AcquireNextFrame` returned `DXGI_ERROR_ACCESS_LOST`. This differs from the standalone reader's release-side failure and from either access denial or an abandoned wait. The original service was restored. This diagnostic trial did not launch Moonlight.

### Two startup failures that can look like an empty stream

- **Producer:** With the Windows x64 CI package, a pipe that closed before its first `RDM1` header was reproducible by changing only the child working directory from an ordinary drive path to its `\\?\` spelling. Changing only the executable path did not cause that result. A 16-byte header from a standalone capture distinguishes an early startup failure from a downstream playback problem; it does not prove that a frame reached the player.
- **Receiver:** If the paired state directory exists but the local receiver exits with code 2 before it listens, compare the spelling of the state argument. The same package opened three IPv4 loopback TCP listeners with the ordinary drive path and reported a canonical-path error with its extended-length spelling. Changing only the receiver working directory did not reproduce this failure. Keep the original state and pairing keys; do not create a fresh fixture to hide the error.

If the picture freezes, record the last visible marker and the time of the next remote change. Compare producer, relay, receiver and decoder observations before assigning a cause. Keep failed checks as failures rather than substituting the synthetic feed or native RustDesk rendering. Record any skipped checks explicitly; keep PINs, passwords, pairing keys and unrelated screen content out of the report.
