# Loopback GameStream smoke test (Windows x64)

Two-sided single-machine acceptance gate for the synthetic test pattern only. It does not test the real desktop, capture pipeline, or production host. No port forwarding, relay, listener proxy, firewall changes, or external network access.

> Run only the approved RustDesk developer CLI from the same feature branch. It must refuse to launch Moonlight unless it verifies the explicitly supplied Sunshine executable and PID, live process path, and required IPv4 loopback TCP listeners belong to that PID. Require isolated Moonlight portable-profile confirmation. Any failed or ambiguous check is a hard stop; do not bypass it.

## Preconditions

- Windows x64; existing built Sunshine, RustDesk developer CLI, and stock Moonlight Qt client. Do not build or download anything for this test.
- Use a new, empty state directory and a dedicated Moonlight portable directory containing `portable.dat` beside the executable plus a fresh/empty Moonlight INI. Do not use ordinary or production Moonlight state. Disable automatic host discovery and close the portable GUI. The wrapper checks the portable marker; the operator, not the wrapper, checks these profile preconditions.
- Leave unrelated services running. Check port availability before starting the dedicated process. Select base port P=49000 if available; Sunshine accepts 1029–65514. Offsets: HTTPS P-5, HTTP P, RTSP TCP P+21, video/control/audio UDP P+9/+10/+11. Moonlight discovers endpoints via serverinfo, not a generic client-wide base-port remap.

## 1. Start dedicated synthetic Sunshine

In PowerShell, use paths to already-existing binaries:

```powershell
$SunshineExe = (Resolve-Path 'C:\path\to\sunshine.exe').Path
$StateDir = Join-Path $env:TEMP ('loopback-gamestream-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $StateDir | Out-Null
$BasePort = 49000
& $SunshineExe --loopback-gamestream $StateDir $BasePort
```

Keep this console open. This opt-in role binds IPv4 127.0.0.1, advertises only synthetic Desktop (ID 1), disables host input, and reads the PIN from stdin. It stores TLS key/certificate, pairing records, and logs in the selected state dir. It is not desktop capture and does not launch a real app. Startup/bind failure means stop; do not fall back to normal Sunshine or another port.

## 2. Verify process/listeners; run authoritative probe

In a second PowerShell console set `$BasePort` and `$SunshineExe` to the same values as above. Use the PID of the exact process started above (do not select by name when ambiguous). Record path, PID, and start time:

```powershell
$SunshinePid = <PID-from-the-launched-process>
Get-Process -Id $SunshinePid | Select-Object Id, Path, StartTime
Get-NetTCPConnection -State Listen |
  Where-Object { $_.LocalPort -in @(($BasePort - 5), $BasePort, ($BasePort + 21)) } |
  Select-Object LocalAddress, LocalPort, OwningProcess
```

Each required TCP listener must be exactly 127.0.0.1 and owned by SunshinePid; process path must equal SunshineExe. Wildcard/non-loopback address, missing listener, path/PID mismatch, or ambiguity is a hard failure. UDP is delayed-bound until streaming; delayed-bind failure must reject the session, not relax the gate. The role marker is supplemental only; kernel-observed path, liveness, ownership, and address are authoritative.

```powershell
& 'C:\path\to\rustdesk-dev.exe' --loopback-gamestream probe $SunshinePid $SunshineExe $BasePort
```

Proceed only if probe passes.

## 3. Pair using only isolated Moonlight profile

```powershell
& 'C:\path\to\isolated\moonlight.exe' pair "127.0.0.1:$BasePort"
```

Moonlight displays a four-digit PIN. Type it manually into the foreground Sunshine console and press Enter. Never pipe/automate/log the PIN. Wait for pairing success. If already paired or host not found, stop; do not reuse production credentials or repair an existing profile.

## 4. Guarded synthetic stream

```powershell
& 'C:\path\to\rustdesk-dev.exe' --loopback-gamestream stream $SunshinePid $SunshineExe 'C:\path\to\isolated\moonlight.exe' $BasePort --confirm-isolated-profile
```

The wrapper rechecks Sunshine process/listener ownership, the portable marker, and the explicit profile confirmation before spawning Moonlight. Expected: synthetic animated Desktop test pattern appears and remains stable for at least 30 seconds. Listen for the synthetic tone. With the player focused, send one harmless key press and one mouse movement. Check the host reports a nonzero discarded-input count without logging key values or injecting on the system. Do not send touch, pen or controller input. Independently observe the printed Moonlight PID’s actual connection destinations during playback; the wrapper only verifies the Sunshine listeners. UDP endpoint listings alone do not identify a remote peer. Any alternate/cached remote address, failed endpoint proof, or UDP delayed-bind failure fails closed and stops the session.

Disconnect within Moonlight (default Ctrl+Alt+Shift+Q). The launcher exits after spawning the client and does not own a stop command. Do not use Moonlight `--quit-after`: it asks the host to quit the streamed application after a graceful session.

## 5. Evidence and cleanup

Retain a redacted record of: Sunshine path/PID/start time/base port; the three TCP listener address/port/owner rows before and during stream; probe/stream gate results and confirmation actual client endpoint stayed loopback; redacted Sunshine console and `loopback-gamestream.log`; timestamps and 30-second stability result; UDP delayed-bind and shutdown outcomes. Never include PIN, private key, pairing file contents, or secrets. On failure preserve state/logs; do not retry with relaxed gates.

Stop Sunshine with Ctrl+C in its original console; verify process exits and listeners disappear. Retain dedicated state and portable profile according to evidence-retention policy; do not automatically delete them. Do not leave the host running.

## Fail conditions

Fail for any non-loopback/wildcard listener, listener owned by another PID, executable mismatch, stale/reused profile, already-paired host, unproven loopback client endpoint, missing/unstable video, input injection, delayed-bound UDP failure, or missing evidence. Do not switch to normal Sunshine, modify firewall, forward ports, add proxy, or waive a guard.

## Why the endpoint check is separate

Moonlight can match a supplied host to a saved UUID or name and try other addresses from that entry. Supplying a loopback address is not, by itself, proof of the eventual route. A clean dedicated portable profile limits the candidates; observed traffic establishes which address was actually used.
