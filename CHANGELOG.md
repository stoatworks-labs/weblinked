# Changelog

## v1.3.2 — 2026-12-22

### Changed

- **On a Mac, WebLinked checks for Local Network access when it starts**, and asks for it if
  it's missing. NDI and OMT need it to reach other machines. If it's been refused, WebLinked says
  so and opens the right page of System Settings. The camera and microphone are still asked for
  only when a page wants them. Windows and Linux are unchanged.

## v1.3.1 — 2026-10-18

The engine is the same as v1.3.0. What's new is the evidence: the DeckLink fixes
for #12 and #13 have now run on a real card. Daniel Nyström put them through the
test recipe and an eight-hour soak with faults thrown at it, on the UltraStudio
Mini Replay 12G that found both bugs, with no hang. I still haven't run them on a
card myself; section 40 of `docs/04-verification.md` has Daniel's figures.

## v1.3.0 — 2026-10-16

All four of these come from Daniel Nyström (@speakman), who found them on a real
rig (an UltraStudio Mini Replay 12G keying into an ATEM) and wrote the first two
himself.

### Added

- **`--key-premultiplied`: a premultiplied fill, for a keyer that wants one.**
  Applies to the next `--decklink`, with `--key`. A keyer set to premultiplied key
  (an ATEM DSK with Pre Multiplied Key on) takes Chromium's premultiplied buffer
  as it is. Given the straight fill WebLinked otherwise sends, it adds the whole
  fill colour wherever alpha is partial, so soft edges, fades and translucent
  plates come out too bright. Daniel measured it through the UltraStudio into an
  ATEM SDI Extreme ISO: white at 43% alpha over green read 182,255,176 with the
  straight fill and 117,255,111 premultiplied, against 119,254,113 expected. The
  settings page has it as a tick box under the DeckLink's keying, so **Apply**
  keeps it rather than quietly going back to a straight fill. By Daniel Nyström
  (@speakman), #11.

### Fixed

- **The DeckLink backend didn't build against SDK 14.3 or later.** 14.3 moved a
  frame's pixels onto `IDeckLinkVideoBuffer`, to be written between
  `StartAccess` and `EndAccess`. WebLinked now does that on 14.3 and later and
  carries on as before on older SDKs; it builds against both 12.0 and 16.0. By
  Daniel Nyström (@speakman), #10.

- **After a stall longer than the DeckLink's queue, every frame stayed late for
  ever.** Frame N was scheduled at N frame-durations and nothing ever moved N,
  so once the process had stood still for longer than the queue (a three-second
  SIGSTOP did it, and so can a heavily loaded machine) every later frame went to
  the card behind its playhead: Daniel saw 253,368 of 269,280 frames late over
  the following hour. Before each frame the output now asks the card where its
  playhead is, and if the schedule has fallen behind it, moves forward to the
  playhead plus the preroll. The card holds its last frame across the skipped
  slots, as it was doing anyway, and the sound moves with the picture. Display
  times are also now in the card's own time base, so they're exact at 59.94,
  where the old microsecond one drifted a third of a microsecond a frame.
  `reanchors` in `/api/state` counts how often it happened. Reported by Daniel
  Nyström (@speakman), #13.

- **A deadlock inside the DeckLink driver took the output and the control API
  down with it, for good.** Daniel caught it twice in a day: after repeated
  output disable/enable cycles, and after repeated SIGSTOP/SIGCONT. The SDK's
  completion thread deadlocked on its own allocator lock while releasing a frame;
  WebLinked's clock thread, holding the engine's lock, then joined it inside
  `CreateVideoFrame`; every `GET /api/state` then waited for the engine's lock;
  and the HTTP server, with a thread per connection and no limit, had 1,410
  requests parked by the time the process was killed. Reported by Daniel Nyström
  (@speakman), #12. Four changes:
  - **The DeckLink output no longer makes a frame per tick.** It makes a ring of
    them when it starts (twice the preroll plus four) and reuses each one as the
    card hands it back, so no frame is ever destroyed on the SDK's completion
    thread. Built against SDK 14.3 or later, the frames' memory is WebLinked's
    own, handed over with `CreateVideoFrameWithBuffer`, so the SDK's allocator
    pool, where it deadlocked, is not used at all; and that memory is kept when
    the output is disabled and enabled again, so doing that allocates nothing.
    If the card still has every frame when a tick comes round, that tick is
    dropped and counted (`ring_misses`) rather than waited for.
  - **No call into an output is made holding the engine's lock any more,** and
    no lock above the engine is held across a call into an engine either: one
    stuck source no longer holds up adding, removing or reading the others. Each
    output has its own gate with a time limit on it. An output whose driver has
    been stuck for over a second is reported `"stale": true` in `/api/state`,
    with its last figures and how long the call has been stuck
    (`driver_busy_ms`), and the control page says so. A request to change that
    output gives up on it within two seconds with nothing changed, instead of
    hanging, and changes queued behind each other wait up to 30 s, which a
    format change across several cards can need, but give up at once behind
    one that is stuck. `/api/state` itself answers
    within about 200 ms whatever the outputs are doing, which means a supervisor
    that restarts WebLinked when `/api/state` goes quiet will no longer be
    prompted: watch `pacing.last_tick_age_ms` and `outputs[].stale` instead.
  - **A format change no longer freezes the source's other outputs** while each
    card closes and reopens: the clock stops only for the moment the raster
    changes.
  - **The control API serves at most 64 connections at once.** Past that a new
    one gets a 503 with `Retry-After: 1` and is closed, and every connection now
    has a send timeout as well as the idle one.

  A simulated card (`tools/dl_fake_card.cpp`) also showed the old stop sequence
  leaking the frames still queued at each stop, because it removed the
  completion callback before the card flushed them. The new order flushes first.
  None of the DeckLink changes had run on a card at release. On 16 October
  Daniel ran them on the rig that found the bugs, for eight hours with no hang;
  none of it has run on a card here. See section 40 of
  `docs/04-verification.md`.

## v1.2.0 — 2026-10-06

### Added

- **`--kms`: fullscreen on a Linux display with no X server and no GPU.** The
  picture goes straight to the display through the kernel's DRM/KMS interface,
  drawn by the CPU, for boards that have a display controller and little else
  (a BirdDog PLAY, a Raspberry Pi without a desktop). `--rotate 90|180|270`
  turns the picture on its way out, so a page rendered at 1080x1920 fills a
  1920x1080 panel hung on its side; `--scaling` fits, fills or stretches as it
  does for `--screen`, and `--kms-mode` picks the display mode. A static page
  costs almost nothing: a frame the display already has is not copied again.
  See docs/04-verification.md section 38.

### Fixed

- **The black frame sent before a page first paints no longer shares a sequence
  number with that first paint.** Both were 0, so an output that skips frames it
  has already drawn could take the page for a repeat of the black and never show
  it. The black stand-in is now -1, "no paint yet".

- **SIGTERM could leave WebLinked running, still on the network.** A headless
  run on macOS logged the signal and then stayed up for over an hour, its NDI
  source still advertised and its control port still bound, until it was
  killed; Linux did this every time. The shutdown now takes down the NDI
  outputs, the mDNS advertisement and the control API first, before anything
  that can stall, and if the rest has not finished ten seconds later the
  process leaves anyway and the log says which step it was stuck on. Every
  shutdown step is logged, and a second SIGTERM or Ctrl-C exits at once. The
  control API also closes the page's open connections when it stops, instead of
  serving them while the process shuts down. See docs/04-verification.md
  section 37.

## v1.1.0 — 2026-09-30

### Added

- **Show files.** Settings → Show file saves the running show to the computer
  you are sitting at, and loads it back. A show has two halves, **tabs** (which
  pages are open) and **outputs** (each tab's format and where it goes), and
  either can be recalled on its own. Tabs alone swaps the pages under an
  unchanged rig; outputs alone restores the rig on the tabs already open. Also
  available as `GET /api/show` and `POST /api/show/load`. See
  `docs/05-settings.md`.

### Fixed

- **Removing a tab that was playing sound crashed WebLinked, taking every other
  tab off air.** Closing the browser fires its "audio stream stopped" callback,
  which arrived after the tab's engine had been destroyed and reset an audio
  buffer that no longer existed. The browser's callbacks are now cut off from
  the engine before the close starts. See §36 of `docs/04-verification.md`.
- **Pages ran their animations twenty to two hundred times faster than the
  output.** `disable-frame-rate-limit` uncapped the offscreen page: at 1080p50,
  `requestAnimationFrame` ran about 1,400 times a second on a Windows PC and
  nearly 10,000 on an M4 Max. The renderer burned whole cores, which on a
  machine without cores to spare meant slow page loads, heavy memory use and
  animations arriving as cuts. The page now runs at the output rate; renderer
  CPU fell from 102% to 11% on the Windows test machine and its memory from
  210 MB to 33 MB. See §34 of `docs/04-verification.md`.
- **The engine clock dropped frames once the machine went quiet.** The spinning
  renderer had been hiding it: WebLinked now opts out of App Nap on macOS, and on
  Windows its clock waits on a high-resolution timer rather than the 15.6 ms
  system tick.
- **Windows PCs with no GPU painted every frame twice.** CEF started a frame
  capturer before Chromium found there was no hardware GPU, then delivered
  every frame through both it and the software compositor, with identical
  pixels. WebLinked now disables GPU compositing up front when Windows reports no
  hardware adapter. On the 2-core test VM at 1080p50 the GPU process fell from
  44% CPU to 7% and the main process from 34% to 18%.
- **Output held or skipped a frame when a paint came back quickly.** The engine
  asked for the next paint before reading the current one, so a fast paint
  could race the read. It now reads first, and what goes out is always the
  paint requested one tick ago. Held frames on the test VM went from 1.2–2.0 a
  second to none. See §34 of `docs/04-verification.md`.
- **On Windows, WebLinked crashed about a second after starting from
  `C:\Windows\System32`.** That is the default working directory for a
  scheduled task. `weblinked.exe` had no application manifest, so Windows
  reported the OS as Windows 8 to it. Chromium read that from kernel32.dll's
  version and hit an internal check it has no case for. The exe now declares
  Windows 10 and 11 support, as CEF's own samples do. See §35 of
  `docs/04-verification.md`.

## v1.0.5 — 2026-09-28

### Fixed

- **The fullscreen screen output on Windows showed nothing but black.** The
  window opened on the right display and presented every refresh, so its status
  looked healthy, but the D3D11 backend set no viewport and let the default
  rasterizer state cull its fullscreen triangle, so only the black clear ever
  reached the display. Either bug alone was enough. It had never been run before
  it met a real machine. See §33 of `docs/04-verification.md`.

### Added

- `tools/screen_probe_win.cpp`, which checks the Windows screen output by reading
  the desktop back rather than trusting the frame counters.

## v1.0.2 — 2026-08-27

A packaging fix. **If you are on Linux, v1.0.1 was unusable and this is the
release that repairs it** — nothing else here changes how the software behaves.

### Fixed

- **The Linux tarball shipped with no application in it.** `weblinked-engine-1.0.1-linux-x86_64.tar.gz`
  was 355 MB of CEF runtime, resources, `libndi.so.6` and the *test* binary, and
  contained no `weblinked` executable at all. There was nothing in it to run.

  `SET_CEF_TARGET_OUT_DIR()` sets `CMAKE_RUNTIME_OUTPUT_DIRECTORY`, which CMake
  applies only to targets created after it, and it sat below the
  `add_executable`. So on a single-config generator the application linked to
  `build/` while the CEF runtime — and `weblinked_tests`, from the subdirectory
  added later — went to `build/Release/`, and the release step copied only the
  latter. MSVC hid it completely by being multi-config, which is why the Windows
  zip was correct and only Linux shipped empty.

### Changed

- **The verification status now covers Windows and Linux**, which were run on
  real systems rather than signed off on a compile: the unit suite passes on both
  (115 tests, 26191 checks), and NDI was received and decoded by an independent
  receiver on a separate machine, in both directions. The Linux `screen` output
  ran for the first time and renders correctly. See §32 of
  `docs/04-verification.md`.
- **The claim that a downloaded build "cannot do NDI at all" is retired.** It has
  been wrong since the NDI and OMT headers were vendored: both backends compile
  into every CI artefact and the runtime ships beside the binary. Only DeckLink
  and AJA still need a local build.

### Known issues

- **`SIGTERM` and `SIGINT` do not stop WebLinked on Linux.** The process survives
  both and needs `SIGKILL`, which leaves the control port bound. This matters
  under systemd or Docker, which stop a service with `SIGTERM`. The cause is not
  this project's signal handling — the handler, the watchdog and `beginShutdown()`
  all run, on the UI thread, and `CefRunMessageLoop()` does not return.
  Unaffected on macOS and Windows.
- **Windows frame-rate performance is still unmeasured.** The machine available
  for testing has two cores and no GPU driver, so it demonstrates function and
  proves nothing about throughput.

## v1.0.0 — 2026-08-14

The engine grew its own menu-bar icon, and the separate launcher that existed to
provide one was retired. Windows and Linux stopped being platforms that only
ever compiled.

### Added

- **A menu-bar / system-tray icon, on all three platforms.** `NSStatusItem` on
  macOS, `Shell_NotifyIcon` on Windows, a StatusNotifierItem through
  libayatana-appindicator on Linux. It carries the version, a live source count
  read as the menu opens rather than on a timer, *Open control page*, *Copy
  control address*, *Reveal log*, and a *Quit* that goes through the same
  orderly path `SIGTERM` does — so NDI senders and cards are released rather
  than dropped. `--no-tray` turns it off, and a machine with no desktop simply
  does not get one and says so in the log.

  This is not the operator window returning. That was a CEF *browser*, and the
  crash was a runtime-style conflict specific to browsers; a platform status
  item owns no browser. See rule 9 and section 31 of `docs/04-verification.md`.

- **A four-tier test lab**, on the Unraid host: containers that build and
  exercise Linux headlessly and host a tray, a KDE VM, and a Windows **x86_64**
  VM. Windows mattered most — the only Windows machine here before was ARM64,
  so no shipped Windows binary had ever run on its own architecture.

### Changed

- **The separate Tauri tray launcher is gone.** It existed to give this process
  a desktop presence and cost a second ~140 MB download carrying a duplicate
  copy of the engine. There is now one download per platform.
- **Preview outputs are permanent.** The control page's preview can no longer be
  removed, renamed or turned into another kind of output. Editing that row into
  an NDI feed used to succeed, take the preview away, and leave the pane black
  with nothing in any log to explain it.

### Fixed

- **The Linux build could never start without a display.** CEF dies inside
  `CefInitialize` with "Missing X server or $DISPLAY". `--ozone-platform=headless`
  is what makes a headless render host work, and it was undocumented.
- Three Windows tray faults that all compile silently: `IDI_APPLICATION`
  resolving to the ANSI macro and so being unusable with `LoadIconW`;
  `NOTIFYICON_VERSION_4` moving the callback event into `LOWORD(lParam)`, which
  would have left the icon visible and its menu permanently dead; and
  `Shell_NotifyIcon`'s return value being discarded, so the log claimed an icon
  was installed without knowing whether it was.

### Known

- **The Windows build needs MSVC 14.51 (VS 2026) or newer.** `web_assets.h`
  embeds the control page as one ~60 KB raw string literal and MSVC 14.44 still
  enforces the old 16380-byte cap, failing with C2026 pointing at that file
  rather than at the compiler.

## v0.8.0 — 2026-08-10, never tagged on its own; shipped in v1.0.0

### Added

- **WebLinked advertises itself over mDNS.** The control API is published as
  `_weblinked._tcp` on its own port, so rookery, the Companion module and any
  DNS-SD browser can find an instance without an address being typed in. On by
  default; `--no-mdns`, or `"mdns_enabled": false` in a config file's `control`
  block, turns it off for networks where multicast is filtered.

  The TXT record carries the version, a stable id, whether a token is required,
  and — the part that matters — the **OSC port and prefix**. Neither is
  reported anywhere in the HTTP API, so anything that found an instance by
  other means had to assume 7655 and `/weblinked`. OSC is fire-and-forget, so a
  wrong assumption produces an instance that polls perfectly healthy and
  silently discards every command sent to it.

  Registration goes through the system responder on macOS (`dns_sd`, in
  libSystem) and Windows (`DnsServiceRegister`, resolved at run time so a
  pre-1703 Windows degrades rather than failing to start). Linux uses avahi,
  opened at run time exactly as libndi is — a machine without it loses the
  advertisement and nothing else.

- **`--name`** sets what an instance is called on the network. Without it, the
  name is the host name and the control port — the port always, because two
  instances on one host is a supported arrangement and a name that only becomes
  unique under the responder's conflict resolution tells an operator nothing.

- **`/api/settings` reports a `discovery` block**: whether advertising was
  asked for, whether it is actually happening, and when those differ, why.

- **`tools/mdns_probe`** browses for advertisements and then *connects to the
  address each one publishes*, which is the check `dns-sd -B` and
  `avahi-browse` do not do.

### Note

An instance bound to loopback — the default — **does not advertise**. It would
publish a record resolving to the browsing machine's own loopback, appearing in
every fleet list on the subnet and failing every connection from them. Use
`--bind 0.0.0.0` to be discoverable; the reason is logged and shown in
`/api/settings` either way.

## v0.7.1 — 2026-08-08

Packaging, and a second hardware verification of the DeckLink output. Nothing
about how the engine renders changed; all of this is about which file you get,
what happens when you open it, and what has now been measured on a real card.

### Fixed

- **The Windows build is repaired.** The shared-surface work added the vendored
  Spout sources to `weblinked_engine`, and they had never been through a tagged
  Windows build — v0.7.0 predates them. `SpoutFrameCount.cpp` reaches the
  multimedia timer through `<windows.h>`, which only pulls in `<mmsystem.h>`
  when `WIN32_LEAN_AND_MEAN` is absent; this build defines it globally, so
  upstream code that compiles everywhere else failed here with `'TIMECAPS':
  undeclared identifier`. The Spout sources now force-include `mmsystem.h` and
  link `winmm`, which fixes it without editing anything under `third_party/`.

- **A double-click no longer looks like a broken build.** The macOS bundle
  carried no icon at all, so Finder drew the blank generic-document tile, and
  the process opens no window by design — so double-clicking `WebLinked.app`
  produced a nameless Dock icon and nothing else. It was running the whole time
  and serving the control page on `:7654`, but nothing said so.

  The bundle now carries `WebLinked.icns`, and a launch with **no arguments at
  all** opens the control page in your default browser once the HTTP server is
  listening. A command line is left alone — it asked for something specific —
  and `--open` / `--no-open` force it either way. This is not a window of our
  own and must not become one: every browser in this process is windowless,
  which forces Alloy runtime style, and that is what removed the operator window
  in v0.5.3. Another application's window has no such problem.

- **The two macOS downloads were indistinguishable.** `weblinked-*.dmg` and
  `WebLinked.Launcher_*.dmg` are different products — the bare render host and
  the tray app with the engine packaged inside it — but the generated download
  table labelled both "Apple Silicon · .dmg disk image" and offered the engine
  first, on the website card as well as in this README. Anyone taking the
  obvious download got the component rather than the product. The launcher now
  leads on every platform and each row says which it is.

### Changed

- **The engine's published files are now `weblinked-engine-*`.** The launcher's
  keep their name. The Windows uninstall registry key is deliberately unchanged,
  so an existing install updates its own Add/Remove Programs entry instead of
  growing a second one.

- **The DeckLink output is verified on a second card profile.** The SDI loopback,
  the colour on the wire at 1080p50 and 1080p25, and the buffer behaviour were
  re-measured on a DeckLink Duo 2 in a four-sub-device half-duplex profile,
  matching the full-duplex results recorded at v0.5.2. The keyer capability guard
  is now exercised in the failing direction too — a profile with no keyer refuses
  cleanly instead of failing at `Enable()`. `docs/04-verification.md` section 19a
  has the numbers, and `tools/dl_profile.mm` is new: it reports the card's
  profile, duplex and keying support, because a Desktop Video profile persists
  and silently invalidates any connector map measured under a different one.

  One defect this surfaced is **not** fixed here: asking for keyed 1080p50 on a
  keyer-less profile returns the link-bandwidth message, which names lower rates
  as a remedy that profile cannot use either.

## v0.7.0 — 2026-08-01

Two things, both about WebLinked being usable somewhere other than a terminal.

### Added

- **A fullscreen GPU output.** `--screen[=display]` puts the rendered page
  fullscreen on an attached display — a projector, a confidence monitor, an LED
  processor fed from a GPU head. `--scaling fit|fill|stretch` handles a head
  whose shape does not match the raster, and both are editable from the settings
  page, which now lists real monitors rather than asking for an index.

  It is an `IOutput` like the preview, so it takes the same frames SDI and NDI
  take and cannot drift from them. It is deliberately **not** a second Chromium
  window: every browser here is windowless, which forces Alloy runtime style, and
  a windowed one defaults to Chrome style — running both is what segfaulted the
  GPU process and removed the operator window in v0.5.3. This uploads frames the
  engine already produced and draws them with Metal.

  Presentation is paced by the **display**, not by `--format`. A 50 Hz page on a
  60 Hz head repeats frames rather than tearing, so `presented` and `frames` in
  `/api/state` are expected to differ; `dropped` counts frames overwritten before
  a refresh could show them. Measured at 1080p25 on a 50 Hz panel: 25 submitted a
  second, 50 presented, zero dropped.

  Verified on macOS: picture, all three scaling modes, live add and remove, and
  the error when a display index does not exist. Windows (D3D11) and Linux
  (X11 + EGL) are written and have never been run. `state.displays` is new, and
  `weblinked_tests` is 81 tests, up from 74.

- **A background colour, per output.** Each output now composites the page over
  either its own transparency — unchanged, and still the default — or a flat
  colour, chosen per output and toggled from the settings page, the settings
  file, or `POST /api/output/background`. The same graphic can therefore leave
  one process twice: as a key down an SDI keyer or an NDI feed with alpha, and
  over green for a switcher that only has a chroma keyer.

  One browser paint still serves every output. The composite happens in the frame
  path, cached per colour per tick, so four feeds on the same green cost one
  composite between them; it takes premultiplied BGRA straight from Chromium,
  which is exactly what the `over` operator wants.

  Changing a background does **not** restart the output — the background is a
  field on the spec rather than an entry in `options` for that reason, since
  nothing in a backend acts on it and reopening a DeckLink to nudge a green
  would drop frames on air. Measured off the wire with `ndi_probe`: every band
  of `tools/alphabars.html` within one code value of an independently computed
  reference, and unpainted areas landing on exactly the colour asked for rather
  than a shade off it. Two senders on different colours from one paint, and 4,687
  ticks with two of them compositing at zero dropped ticks. See section 22 of
  `docs/04-verification.md`. `weblinked_tests` is 89 tests, up from 81.

- **The launcher now carries WebLinked inside it**, so the macOS download is one
  install rather than two applied in the right order. It ships as an archive the
  launcher expands to Application Support on first run — never nested, because an
  ad-hoc signed bundle carrying five helper `.app`s inside another one is exactly
  where Gatekeeper kills the helpers silently. `launcher/README.md` used to argue
  against embedding for that reason and for Tauri's resource walk; both are now
  addressed rather than avoided, and the reasoning is recorded there.

  The launcher `.app` grows from 3.8 MB to about 142 MB and the first Start takes
  a few seconds to unpack. A build with no archive falls back to
  `/Applications/WebLinked.app`, so `tauri dev` is unchanged. Launcher tests are
  15, up from 9.

### Changed

- `docs/01-architecture.md` no longer claims there is no platform windowing code
  — there is now, for the screen output. The rule that was actually doing the
  work is stated instead: no toolkit renders our UI, and no browser in this
  process owns a window.
- `config.rs` gains a `{runtime}` placeholder alongside `{resource}`. It is
  vendored from av-launcher and **needs carrying upstream**.

### Fixed

- **The screen output's window landed off-screen on every display except the
  main one.** `initWithContentRect:...screen:` interprets its rect relative to
  the origin of the screen it is given, while `-[NSScreen frame]` is global, so
  the offset was applied twice. The main display's origin is (0,0), so it worked
  there and nowhere else. The failure was thoroughly convincing: `open()`
  succeeded, the display link ran on the correct head at its exact refresh rate,
  and `presented` climbed at 60/s against a 50 Hz source — the right ratio, on
  the right display, with nothing on any screen. Found by screenshotting both
  displays and finding the picture on neither.
- **The screen output's window was released twice**, which took the process down
  on the second remove/add cycle. `NSWindow.isReleasedWhenClosed` defaults to YES
  for a window built with `initWithContentRect:`, so `-close` had already
  released it. Over-releases do not fault where they happen — this one died on
  the main thread inside `objc_autoreleasePoolPop`, with a backtrace containing
  nothing of ours, which reads exactly like a CEF bug. Found by running the
  add/remove test twice rather than once.


## v0.6.1 — 2026-07-31

The SDI path stops being an assumption. A DeckLink was connected for the first
time in this project's life, and most of what `docs/04-verification.md` listed as
unknown about DeckLink is now measured.

### Fixed

- **Keying now says what to do when the card refuses it.** A DeckLink Duo 2
  accepts 8-bit BGRA at 1080p25, 1080i50 and 720p50 but **not** at 1080p50: alpha
  needs an RGBA format, and RGBA costs roughly twice the link rate of the 4:2:2
  that fits the same raster. Nothing in the code was wrong, but the message
  stopped at "unsupported" — and the
  `SupportsExternalKeying`/`SupportsInternalKeying` guard *passes* on such a card,
  because it genuinely has a keyer, so the refusal lands one layer down at the
  pixel format. Capability and bandwidth are different questions. The error now
  asks the card which rates it would accept with alpha and names them.

### Added

- **`tools/sdi_probe.mm`** — an independent SDI receiver, the DeckLink twin of
  `ndi_probe`. Captures on a DeckLink input and checks colour against a BT.709
  reference written separately from the application's own maths, so it proves
  what came back off the wire rather than restating what was sent.
- **`tools/dl_scan.mm`** — answers "is anything arriving, and on which
  sub-device". Counts `no-source` frames separately from good ones, which
  distinguishes an unplugged input from a mispatched one from a sub-device that
  is inactive in the card's current profile.
- **`tools/alphabars.html`** — four bands of known alpha, for measuring a keyed
  fill.

### Verified (see docs/04-verification.md section 19)

- **Colour on an SDI wire.** All eight bars exact against an independent BT.709
  reference, at 1080p50 and 1080p25, captured off a real loopback.
- **Pre-roll and buffer level**, which docs had listed as unknown since v0.1.0:
  `buffered_frames` sat at 6 for a two-minute soak at 1080p50 with **zero**
  dropped ticks.
- **Key + fill carries straight alpha.** A 50%-alpha green measures Y=132 off the
  wire; premultiplied it would be ~95 — the exact value the NDI path produced
  before `unpremultiplyBgra` existed. The bug that was real on NDI is not present
  on SDI. Invisible on opaque graphics, so only this settles it.
- **Internal keying engages over a live incoming signal**, driven by two
  WebLinked processes at once — the arrangement v0.5.2 made possible.

Still unmeasured on DeckLink: the key channel itself, the internal-keying
composite, audio over SDI, and genlock over hours. AJA is unchanged — no card.

## v0.6.0 — 2026-07-31

The operator window is gone, tabs are reachable, and the tray launcher ships.

### Changed

- **WebLinked no longer opens a window.** It is a render host and a control
  server; the control page it already serves is the whole UI. The window it used
  to open never worked in a released build — it came up correctly sized, titled
  `WebLinked - Chromium`, and completely empty, with the GPU process segfaulting
  on startup every time. Every source browser here is windowless, windowless
  rendering always uses Alloy runtime style, and a windowed browser defaults to
  Chrome style, so the process ran two runtime styles at once. Measured rather
  than assumed: a headless run crashes the GPU process zero times, a windowed run
  crashes it every time. It also never had a menu bar, so it could not be quit
  from one. `--headless` is accepted and ignored.
- **Keying is described in the operator's terms**, not the SDK's: **Fill only**,
  **Key + fill** and **Overlay** rather than off/external/internal. Same wire
  values, so existing settings files and `--key` are unaffected.

### Added

- **The tray launcher is now a released artefact** (`WebLinked Launcher_*`), for
  macOS, Windows and Linux. It starts and stops WebLinked, picks which interface
  the control page binds to, and opens it. It expects WebLinked already
  installed, and each platform ships the config for its own install path.

### Fixed

- **A second tab could not be created from the UI at all.** The source strip hid
  itself below two sources — and the `+` button lived inside it, so a fresh
  launch with one source had no way to reach a second. Running several pipelines
  has worked in the API and in `--config` since v0.4.0; it was simply unreachable
  from the page. The strip is now always visible and is the tab bar.
- **Adding a source no longer walks through three `prompt()` boxes**, which could
  not be corrected once past, could not report why the server refused, and are
  blocked outright by some kiosk shells. It is an inline form that stays open
  with your values in it when something is rejected, and refuses a duplicate id
  before sending anything.
- **AJA advertised a keyer it does not implement.** `aja_output.cpp` contains no
  keying code, so the control wrote an option nothing read. Removed from the UI
  until the backend exists.
- **The launcher no longer installs as `WebLinked.app`**, which collided with
  WebLinked itself in `/Applications`. It is `WebLinked Launcher.app`,
  `works.stoat.weblinked.launcher`.

## v0.5.2 — 2026-07-31

The launch failure that made a second instance impossible.

### Fixed

- **"Your profile could not be loaded correctly" on launch.** WebLinked never
  set a Chromium profile directory, so every instance fell back to CEF's
  default — a single directory shared by every CEF application on the machine.
  Chromium permits exactly one browser process per profile directory, so a
  second WebLinked (or an unrelated CEF app) took the lock first and the next
  one came up with a dialog instead of a picture. Each instance now gets
  `…/WebLinked/profiles/<control port>` of its own, which also means **several
  instances can run at once**, which they could not reliably do before.
  `--cache` still names a profile explicitly and still has to be unique per
  instance. See [docs/05-settings.md](docs/05-settings.md).
- **A reused control port** is now reported as one — `control port 7654 … is
  already in use` — and checked before Chromium starts. It previously reached
  the profile lock first and surfaced as the dialog above, which said nothing
  about ports.

## v0.3.0 — 2026-07-31

A settings page, diagnostics you can reach without a shell, a tray launcher, and
the crash that testing found.

### Added

- **A settings page.** Outputs can be added, edited, removed, started and
  stopped from the browser, with only the fields each backend actually has — an
  NDI sender gets a name and alpha, a DeckLink gets a device index and keying.
  Editing replaces an output *in place*: if the new settings cannot open, the
  previous output is restarted and the reason is shown, because renaming an
  output must not be able to leave you with none. Also raster, colour matrix,
  pacing, and what a new tab does. New `POST /api/output/update`, `/api/pacing`,
  `/api/settings/apply`.
- **Settings that persist.** `Save` writes what is actually running — never what
  was asked for, so a card that failed to open is not recorded as working — to
  `~/Library/Application Support/WebLinked/settings.json` and its equivalents.
  The next launch reads it back, and **anything given on the command line still
  wins**. Written to a temporary file and renamed, so an interrupted save costs
  the new settings rather than the old. `--settings`, `--no-settings`,
  `$WEBLINKED_SETTINGS`. See [docs/05-settings.md](docs/05-settings.md).
- **Diagnostics in the app.** The live log with levels coloured and the level
  changeable *while the fault is happening*; a crash report on demand; and the
  diagnostics bundle as a **download** rather than a path on a machine you are
  not sitting at. New `GET /api/log`, `GET /api/diagnostics/bundle`,
  `POST /api/log/level`, `POST /api/diagnostics/report`.
- **A tray launcher** in [`launcher/`](launcher/), the fleet's av-launcher shell
  configured for WebLinked: pick an interface and port, start and stop, open the
  control page, live in the menu bar. It runs WebLinked `--headless` so there is
  only ever one UI. The launcher builds and its config is unit-tested against
  the file it ships; it has **not** been clicked through against a live
  WebLinked.
- **`--popups navigate|block`** and **`--no-interactive`**.

### Changed

- **The interactive preview is on by default.** It is the only way to reach a
  page that wants a click before it shows anything, and an operator who has to
  find a toggle first usually concludes the preview is broken. Still outlined
  whenever it is armed, because it is the on-air output; `--no-interactive`
  restores the old behaviour, and the engine's answer is in `/api/state` so
  every browser opened on one instance agrees.
- The control page is three views — Control, Settings, Diagnostics — as tabs
  rather than pages, so switching costs neither the preview stream nor the
  state poll.

### Fixed

- **Clicking a link that opened a new tab took the application down.** CEF's
  answer to `target="_blank"` is a second browser parented to the first, and the
  source browser here is windowless — there is nothing to parent it to. The
  route there was worse than the crash: the popup arrived at the same client,
  rebound its browser reference, and left the engine's frame requests,
  navigation and input pointed at a browser nothing was reading. Popups are now
  always cancelled and the URL handled instead — loaded in place by default,
  or dropped. Measured by clicking both a `target="_blank"` link and a
  `window.open` through `/api/input` and watching frames keep flowing.
- **Closing a popup quit the application.** The operator window's client called
  `CefQuitMessageLoop()` from `OnBeforeClose` without checking which browser had
  closed, so a popup opened from the control page took the outputs with it. It
  now counts its browsers and quits on the last, and closes popups on shutdown
  rather than leaving one holding the message loop open after a SIGTERM.
- **Changing pacing silently stopped the output.** `setPacing` set a flag only
  `requestFrame()` read, but `external_begin_frame_enabled` is fixed when a
  browser is created — so switching to the internal timer stopped us asking for
  frames from a browser that does not paint on its own. No frames, nothing in
  any log. It now rebuilds the browser at the same URL.
- **The settings page offered an option that does nothing.** `.check { display:
  flex }` outranks the browser's own `[hidden] { display: none }`, so an alpha
  checkbox appeared on the preview output. Found by asserting field visibility
  from the live DOM rather than by looking at it.
- `matrix` and `pacing` were plain members read by the clock thread outside the
  mutex and now writable from the control surface; both are atomic.

### Verified

66 tests, 24,999 checks. The popup fix against both routes and both policies,
with frames measured after; settings saved, restarted into, and overridden by
the command line; every new endpoint exercised; the control page loaded in a
browser with no console errors and its per-backend fields asserted from the DOM.
See [docs/04-verification.md](docs/04-verification.md) sections 10–14.

## v0.2.0 — 2026-07-31

Alpha output, an interactive preview, and the fixes that came out of testing the
operator window for the first time.

### Added

- **DeckLink key + fill.** `--key[=external|internal]` drives the card's keyer
  through `IDeckLinkKeyer`, switching the output to 8-bit BGRA so the alpha
  survives. Checks `SupportsExternalKeying`/`SupportsInternalKeying` first, so an
  unsupported card gets a message rather than a bare failure, and pre-rolls
  transparent rather than opaque black — which would otherwise punch a black hole
  through whatever is behind the key for the first few frames.
- **An interactive preview.** The control page can forward clicks, scrolling and
  typing to the live page — enough to dismiss a cookie banner, close a modal or
  sign in on a machine whose browser is otherwise unreachable. Off by default and
  outlined when armed, because it is the on-air output. New `POST /api/input`.
- **`tools/clock.html`**, a time-of-day clock, and **`tools/screenshots.sh`** to
  regenerate the README images.
- `SourceConfig` / `AppConfig`: a pure-data, unit-tested description of a
  pipeline. Groundwork for running several sources in one process; nothing
  constructs it yet.

### Fixed

- **Alpha was carried wrongly.** Chromium composites premultiplied and NDI, OMT
  and a DeckLink keyer all expect straight alpha, so a 50%-opaque green went out
  at Y=95 where it should be 173. Every partially transparent pixel was too dark
  — soft edges, drop shadows and fades all rendered muddy — and the error is
  invisible on fully opaque graphics, which is why it survived. Measured over NDI
  against a real receiver, before and after.
- **macOS needs an `NSApplication` subclass implementing `CefAppProtocol`.**
  Without it the process died with an uncaught `NSInvalidArgumentException` on
  `-[NSApplication isHandlingSendEvent]` as soon as a real window pumped events.
  Invisible to `--headless`, which is all that had ever been tested.
- **Shutdown left the process alive.** `CefRunMessageLoop()` does not return
  while a window is open, and `CefShutdown()` blocks while any `CefRefPtr` is
  still held. Both presented as a process that logged a clean exit and then sat
  there holding the control port and the NDI source name.
- **Chromium raised a macOS Keychain dialog on every launch**, asking for a
  password-store key. Unacceptable on a machine that is live to air.
- **The control page's script threw on load** — the interaction listeners
  referenced the preview canvas before its declaration, so nothing on the page
  worked and the preview stayed black. Present in v0.1.0's final commits.
- **The preview stopped entirely when `document.hidden` was true.** That covers a
  kiosk shell or an embedded webview, not just a background tab, so the
  confidence monitor could show black while somebody was looking at it. It now
  polls slowly instead of stopping.

### Verified

59 tests, 24,964 checks. NDI end to end including alpha and audio cadence at
59.94; clean shutdown with and without the window; the interactive preview
measured by watching the output rather than the API's return value. See
[docs/04-verification.md](docs/04-verification.md).

## v0.1.0 — 2026-07-30

First release. URL to SDI and video-over-IP: CEF offscreen rendering, clock-driven
frame pacing, NDI / OMT / DeckLink / AJA backends, HTTP and OSC control.

Only the NDI path was verified end to end. DeckLink, AJA and OMT compiled against
real SDK headers but had never touched hardware.
