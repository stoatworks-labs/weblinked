// WebLinked — a URL in, SDI and video-over-IP out.
//
// Process layout on macOS and Windows differs enough to matter:
//
//   macOS: this binary is only ever the browser process. The renderer, GPU and
//          utility processes are the helper .app bundles, which run
//          helper_main.cpp. The CEF framework is loaded at run time by
//          CefScopedLibraryLoader rather than linked, which is the pattern the
//          binary distribution is built for.
//
//   Windows/Linux: this same binary is re-executed for every subprocess type,
//          so CefExecuteProcess must come first and return immediately for any
//          invocation that is not the browser.

#if defined(_WIN32)
// For GetModuleHandle below. NOMINMAX comes from CMakeLists.
#include <windows.h>
// ShellExecuteA, for openInDefaultBrowser. windows.h pulls this in only when
// WIN32_LEAN_AND_MEAN is unset, which is not a thing to depend on.
#include <shellapi.h>
#elif !defined(__APPLE__)
// fork, execlp, _exit and waitpid, likewise.
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_command_line.h"
#include "include/cef_task.h"
#include "include/wrapper/cef_closure_task.h"
#if defined(__APPLE__)
#include "app/mac_application.h"
#include "app/permissions/StoatworksPermissions.h"
#include "include/wrapper/cef_library_loader.h"
#endif

#include "browser/cef_app.h"
#include "control/control_api.h"
#include "core/json.h"
#include "core/rotated_blit.h"
#include "core/settings_store.h"
#include "core/video_format.h"
#include "diag/diag.h"
#include "engine/engine.h"
#include "engine/source_manager.h"
#include "outputs/output.h"
#include "app/tray.h"

#if !defined(__APPLE__)
namespace weblinked {

/// The non-Apple half of the declaration in app/mac_application.h — see the
/// comment there for why this hands the URL to another application rather than
/// opening a browser of our own.
void openInDefaultBrowser(const std::string& url) {
#if defined(_WIN32)
  ::ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
  // Deliberately not system(): the URL would go through a shell, and the
  // control address carries a token often enough to make that worth avoiding.
  //
  // Forked twice so the grandchild is orphaned and init reaps it. A single fork
  // leaves a zombie in the table for as long as this process runs, and this one
  // is meant to run for the length of a show. Only async-signal-safe calls
  // happen between the fork and the exec, which is what makes forking from a
  // process this heavily threaded survivable.
  const pid_t child = ::fork();
  if (child == 0) {
    if (::fork() == 0) {
      ::execlp("xdg-open", "xdg-open", url.c_str(), nullptr);
      // No xdg-open on this box — a headless server is a normal place for that.
      // The address is on stdout and in the log either way.
    }
    ::_exit(127);
  }
  if (child > 0) {
    int status = 0;
    ::waitpid(child, &status, 0);
  }
#endif
}

}  // namespace weblinked
#endif

namespace {

using namespace weblinked;

struct Options {
  std::string url = "about:blank";
  VideoFormat format;
  std::vector<OutputSpec> outputs;
  ControlApi::Config control;
  bool audio = true;
  bool verbose = false;
  ColourMatrix matrix = ColourMatrix::kAuto;
  BrowserSource::Pacing pacing = BrowserSource::Pacing::kExternalBeginFrame;
  std::string cachePath;
  bool interactive = true;
  RenderClient::PopupPolicy popupPolicy =
      RenderClient::PopupPolicy::kNavigateInPlace;
  /// Empty means the platform default. See settings::defaultPath().
  std::string settingsPath;
  /// Whether a saved settings file is read at startup. Anything given on the
  /// command line still wins — see applySavedSettings().
  bool useSavedSettings = true;
  bool wantPreview = true;
  /// Whether to hand the control page to the user's default browser once it is
  /// listening. Defaults to on only when the process was started with no
  /// arguments at all, which in practice means someone double-clicked it in
  /// Finder: this opens no window of its own, so without this a double-click
  /// produces a Dock icon and nothing else, and reads as a broken build. Anyone
  /// who typed a command line asked for something specific and gets no browser
  /// unless they ask; --open and --no-open force it either way.
  bool openControlPage = false;
  /// Whether to put an icon in the menu bar or system tray. On by default where
  /// there is one: this process opens no window, so without it a double-clicked
  /// WebLinked is a Dock icon that does nothing and cannot be quit from the UI.
  /// --no-tray turns it off, which on macOS also keeps the Dock icon — see
  /// installTray().
  bool wantTray = true;
  /// A configuration file describing several sources. Mutually exclusive with
  /// the per-source flags — see resolveSources().
  std::string configPath;
  /// What actually gets started: either the one source the flags describe, or
  /// every source in --config. Filled in by resolveSources() once parsing and
  /// the settings file have both had their say.
  AppConfig sources;

  /// Which of the above the operator actually typed.
  ///
  /// The settings file only fills in what the command line left alone. Without
  /// this, a saved file would quietly override an explicit `--url` — and the
  /// operator would be looking at the wrong page with no clue why.
  struct Given {
    bool url = false;
    bool format = false;
    bool matrix = false;
    bool pacing = false;
    bool interactive = false;
    bool popups = false;
    bool outputs = false;
  } given;
};

void printUsage() {
  std::printf(R"(WebLinked %s — renders a URL to SDI and video-over-IP.

Usage: weblinked [options]

Source
  --url <url>              Page to render. Default: about:blank
  --format <spec>          1080p50, 720p59.94, 1920x1080i25. Default: 1080p50
  --matrix <auto|601|709>  RGB to Y'CbCr matrix. Default: auto (709 at 720+ lines)
  --pacing <external|internal>
                           Who drives frames. Default: external (we do)
  --no-audio               Ignore the page's audio entirely
  --cache <dir>            Persist cookies and storage here. Default: none,
                           which keeps them in memory. Two instances cannot
                           share a directory — Chromium locks it — so give
                           each one its own if you set this at all.
  --popups <navigate|block>
                           What a link that wants a new tab does. navigate
                           (default) loads it here; block drops it. A real
                           popup window is never opened — see docs/01.

Outputs (repeatable; without any, only the preview runs)
  --ndi[=name]             NDI sender. Default name: WebLinked
  --omt[=name]             OMT sender. Default name: WebLinked
  --decklink[=index]       DeckLink device by index. Default: 0
  --aja[=index]            AJA device by index. Default: 0
  --screen[=display]       Fullscreen on a GPU-attached display, by index.
                           Default: 0, the main display. The picture is paced by
                           that display's refresh, not by --format, so a 50 Hz
                           page on a 60 Hz monitor repeats frames rather than
                           tearing. Not a second browser — the frames are the
                           same ones the SDI and NDI outputs get.
  --kms[=card]             Fullscreen on a display driven directly through Linux
                           DRM/KMS: no X server, no compositor, no GPU. For
                           boards with a display controller and little else.
                           card is /dev/dri/cardN, by N or by path. Default: 0.
                           Another program driving the display must be stopped
                           first — only one may. --rotate, --scaling and
                           --kms-mode apply to the next one.
  --rotate <0|90|180|270>  Applies to the next --kms: turn the picture this far
                           clockwise. A screen hung with its top edge to the
                           right needs 270; to the left, 90. Render the page at
                           the turned shape (e.g. 1080x1920p30) to fill it.
  --kms-mode <WxH[@Hz]>    Applies to the next --kms: the display mode to set.
                           Default: the display's preferred mode
  --syphon[=name]          Publish to other applications on this machine as a
                           Syphon source (macOS) or Spout sender (Windows) —
                           Resolume, VDMX, TouchDesigner and the rest.
                           --spout and --shared are the same output. Default
                           name: WebLinked. The page's own alpha survives unless
                           a background is set, which is what makes this the one
                           to reach for when the page is an overlay.
  --stream=<url>           Publish to an RTMP or SRT server: a Restreamer, a
                           YouTube ingest, anything that takes a push. Encoded by
                           an `ffmpeg` on PATH, so this is the one output that
                           needs something installed alongside. Repeatable.
                           --bitrate applies to the next one.
  --bitrate <rate>         Applies to the next --stream, e.g. 6000k. Default:
                           6000k
  --scaling <fit|fill|stretch>
                           Applies to the next --screen or --kms. fit (default) shows the
                           whole frame with bars; fill crops to the display;
                           stretch ignores aspect ratio
  --alpha                  Applies to the next --ndi/--omt: send BGRA with alpha
  --key[=mode]             Applies to the next --decklink/--aja: key + fill.
                           external (default) puts fill and key on separate SDI
                           connectors; internal composites over the card's input
  --key-level <0-255>      Overall keyer opacity. Default: 255
  --key-premultiplied      Applies to the next --decklink only (AJA ignores it),
                           with --key: send the fill premultiplied, for a keyer
                           set to premultiplied key
  --no-preview             Do not run the preview output (the control page needs it)

Control
  --port <n>               HTTP control port. Default: 7654
  --bind <addr>            HTTP bind address. Default: 127.0.0.1
  --token <secret>         Require this token on every HTTP request
  --osc-port <n>           OSC listen port. Default: 7655
  --no-osc                 Do not listen for OSC
  --name <text>            Name to advertise this instance under. Default: the
                           host name and control port
  --no-mdns                Do not advertise over mDNS. Advertising is on by
                           default, and is skipped anyway while the control API
                           is bound to loopback, since nothing off this machine
                           could reach the address it would publish
  --headless               Accepted and ignored; there is no window to suppress.
                           The control page is served over HTTP — open it in a
                           browser, or use the icon in the menu bar / tray
  --open                   Show the control page in your default browser once it
                           is listening. This is the default when the app is
                           started with no arguments at all, as it is by a
                           double-click; a command line gets it only on request
  --no-open                Never open a browser, whatever the launch looked like
  --no-tray                Do not put an icon in the menu bar or system tray.
                           On macOS this also keeps the Dock icon. A machine
                           with no desktop has no tray to skip: the icon is
                           simply not installed and a line in the log says so
  --no-interactive         Do not arm the preview for input on load
  --verbose                Verbose logging
  --help                   This text

Settings
  --settings <file>        Settings file to load and save. Default: the
                           platform's config directory
  --no-settings            Ignore any saved settings file

Several sources at once
  --config <file>          Run every source the file describes, each with its
                           own browser, clock and outputs. Cannot be combined
                           with the source flags above — the file replaces
                           them. --port and --token still apply.
                           The file is the same shape the settings page saves,
                           so the quickest way to write one is to configure a
                           source, save, and copy the entry.

Backends compiled into this build: )", WEBLINKED_VERSION);
  for (const auto& kind : compiledOutputKinds()) {
    std::printf("%s ", kind.c_str());
  }
  std::printf("\n");
}

/// Splits "--flag=value" and returns the value, or an empty string.
std::string inlineValue(const std::string& argument) {
  const auto equals = argument.find('=');
  return equals == std::string::npos ? std::string{} : argument.substr(equals + 1);
}

/// Whether nobody typed anything — a Finder double-click rather than a command
/// line. The process serial number LaunchServices sometimes prepends is not an
/// argument the operator chose, so it does not count as one.
bool launchedWithNoArguments(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]).rfind("-psn_", 0) != 0) {
      return false;
    }
  }
  return true;
}

bool parseArguments(int argc, char** argv, Options& options, bool& shouldExit) {
  bool nextAlpha = false;
  std::string nextKeying;
  std::string nextBitrate;
  int streamIndex = 0;
  std::string nextScaling;
  std::string nextRotate;
  std::string nextKmsMode;
  int keyLevel = 255;
  bool nextKeyPremultiplied = false;

  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    const auto needsValue = [&](std::string& out) {
      const std::string inline_ = inlineValue(argument);
      if (!inline_.empty()) {
        out = inline_;
        return true;
      }
      if (i + 1 < argc) {
        out = argv[++i];
        return true;
      }
      std::fprintf(stderr, "%s needs a value\n", argument.c_str());
      return false;
    };

    if (argument == "--help" || argument == "-h") {
      printUsage();
      shouldExit = true;
      return true;
    }
    if (argument.rfind("--url", 0) == 0) {
      if (!needsValue(options.url)) return false;
      options.given.url = true;
      continue;
    }
    if (argument.rfind("--format", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      const auto parsed = VideoFormat::parse(text);
      if (!parsed) {
        std::fprintf(stderr, "cannot parse format '%s'\n", text.c_str());
        return false;
      }
      options.format = *parsed;
      options.given.format = true;
      continue;
    }
    if (argument.rfind("--matrix", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      if (text == "601") options.matrix = ColourMatrix::kBt601;
      else if (text == "709") options.matrix = ColourMatrix::kBt709;
      else options.matrix = ColourMatrix::kAuto;
      options.given.matrix = true;
      continue;
    }
    if (argument.rfind("--pacing", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      options.pacing = text == "internal" ? BrowserSource::Pacing::kInternalTimer
                                          : BrowserSource::Pacing::kExternalBeginFrame;
      options.given.pacing = true;
      continue;
    }
    if (argument.rfind("--cache", 0) == 0) {
      if (!needsValue(options.cachePath)) return false;
      continue;
    }
    if (argument == "--no-audio") { options.audio = false; continue; }
    // Accepted and ignored. There is no window to suppress any more, but the
    // every script written against the old launcher passes it, and so does
    // an older build; rejecting it would break both for no gain.
    if (argument == "--headless") { continue; }
    if (argument == "--verbose") { options.verbose = true; continue; }
    if (argument == "--no-preview") { options.wantPreview = false; continue; }
    if (argument == "--alpha") { nextAlpha = true; continue; }
    if (argument == "--key-premultiplied") { nextKeyPremultiplied = true; continue; }
    if (argument.rfind("--key-level", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      keyLevel = std::atoi(text.c_str());
      continue;
    }
    if (argument.rfind("--key", 0) == 0) {
      const std::string mode = inlineValue(argument);
      nextKeying = mode.empty() ? "external" : mode;
      if (nextKeying != "external" && nextKeying != "internal") {
        std::fprintf(stderr, "--key must be external or internal, not '%s'\n",
                     nextKeying.c_str());
        return false;
      }
      continue;
    }
    if (argument.rfind("--scaling", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      if (text != "fit" && text != "fill" && text != "stretch") {
        std::fprintf(stderr,
                     "--scaling must be fit, fill or stretch, not '%s'\n",
                     text.c_str());
        return false;
      }
      nextScaling = text;
      continue;
    }
    if (argument.rfind("--rotate", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      BlitRotation rotation;
      if (!blitRotationFromString(text, rotation)) {
        std::fprintf(stderr, "--rotate must be 0, 90, 180 or 270, not '%s'\n",
                     text.c_str());
        return false;
      }
      nextRotate = blitRotationToString(rotation);
      continue;
    }
    // Before --kms, which is a prefix of it.
    if (argument.rfind("--kms-mode", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      int w = 0, h = 0;
      if (std::sscanf(text.c_str(), "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0) {
        std::fprintf(stderr, "--kms-mode must look like 1920x1080 or 1920x1080@60, not '%s'\n",
                     text.c_str());
        return false;
      }
      nextKmsMode = text;
      continue;
    }
    if (argument == "--kms" || argument.rfind("--kms=", 0) == 0) {
      OutputSpec spec;
      spec.kind = "kms";
      const std::string card = inlineValue(argument);
      spec.name = "kms" + (card.empty() ? std::string("0") : card);
      if (!card.empty()) {
        spec.options.set("card", json::Value(card));
      }
      if (!nextRotate.empty()) {
        spec.options.set("rotate", json::Value(nextRotate));
        nextRotate.clear();
      }
      if (!nextScaling.empty()) {
        spec.options.set("scaling", json::Value(nextScaling));
        nextScaling.clear();
      }
      if (!nextKmsMode.empty()) {
        spec.options.set("mode", json::Value(nextKmsMode));
        nextKmsMode.clear();
      }
      options.outputs.push_back(spec);
      options.given.outputs = true;
      continue;
    }
    if (argument.rfind("--screen", 0) == 0) {
      OutputSpec spec;
      spec.kind = "screen";
      const std::string index = inlineValue(argument);
      const int display = index.empty() ? 0 : std::atoi(index.c_str());
      spec.name = "screen" + std::to_string(display);
      spec.options.set("display", json::Value(display));
      if (!nextScaling.empty()) {
        spec.options.set("scaling", json::Value(nextScaling));
        nextScaling.clear();
      }
      options.outputs.push_back(spec);
      options.given.outputs = true;
      continue;
    }
    // --syphon and --spout are the words on the other application's source
    // menu, so both are accepted and both mean the one "shared" kind — see
    // SharedOutput for why there is only one. Not guarded by
    // WEBLINKED_WITH_SHARED, exactly as --screen is not: the factory already
    // tells "unknown output kind" apart from "not compiled into this build",
    // and the second is the more useful message.
    if (argument.rfind("--syphon", 0) == 0 || argument.rfind("--spout", 0) == 0 ||
        argument.rfind("--shared", 0) == 0) {
      OutputSpec spec;
      spec.kind = "shared";
      spec.name = inlineValue(argument);
      if (spec.name.empty()) {
        spec.name = "WebLinked";
      }
      options.outputs.push_back(spec);
      options.given.outputs = true;
      continue;
    }

    if (argument == "--no-osc") { options.control.oscEnabled = false; continue; }
    if (argument == "--no-interactive") {
      options.interactive = false;
      options.given.interactive = true;
      continue;
    }
    if (argument == "--no-settings") { options.useSavedSettings = false; continue; }
    if (argument.rfind("--settings", 0) == 0) {
      if (!needsValue(options.settingsPath)) return false;
      continue;
    }
    if (argument.rfind("--config", 0) == 0) {
      if (!needsValue(options.configPath)) return false;
      continue;
    }
    if (argument.rfind("--popups", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      if (text == "block") {
        options.popupPolicy = RenderClient::PopupPolicy::kBlock;
      } else if (text == "navigate") {
        options.popupPolicy = RenderClient::PopupPolicy::kNavigateInPlace;
      } else {
        std::fprintf(stderr, "--popups must be navigate or block, not '%s'\n",
                     text.c_str());
        return false;
      }
      options.given.popups = true;
      continue;
    }

    if (argument.rfind("--ndi", 0) == 0 || argument.rfind("--omt", 0) == 0) {
      OutputSpec spec;
      spec.kind = argument.compare(0, 5, "--ndi") == 0 ? "ndi" : "omt";
      spec.name = inlineValue(argument);
      if (spec.name.empty()) {
        spec.name = "WebLinked";
      }
      if (nextAlpha) {
        spec.options.set("alpha", json::Value(true));
        nextAlpha = false;
      }
      options.outputs.push_back(spec);
      options.given.outputs = true;
      continue;
    }

    if (argument.rfind("--stream", 0) == 0) {
      std::string url;
      if (!needsValue(url)) return false;
      OutputSpec spec;
      spec.kind = "stream";
      spec.options.set("url", json::Value(url));
      if (!nextBitrate.empty()) {
        spec.options.set("bitrate", json::Value(nextBitrate));
        nextBitrate.clear();
      }
      // The URL carries a stream key, so the output *name* must not: the name
      // goes into the log, /api/state and any diagnostics bundle.
      spec.name = "stream" + std::to_string(streamIndex++);
      options.outputs.push_back(spec);
      options.given.outputs = true;
      continue;
    }

    if (argument.rfind("--bitrate", 0) == 0) {
      if (!needsValue(nextBitrate)) return false;
      continue;
    }

    if (argument.rfind("--decklink", 0) == 0 || argument.rfind("--aja", 0) == 0) {
      OutputSpec spec;
      spec.kind = argument.compare(0, 10, "--decklink") == 0 ? "decklink" : "aja";
      const std::string index = inlineValue(argument);
      spec.deviceIndex = index.empty() ? 0 : std::atoi(index.c_str());
      spec.name = spec.kind + std::to_string(spec.deviceIndex);
      if (!nextKeying.empty()) {
        spec.options.set("keying", json::Value(nextKeying));
        spec.options.set("key_level", json::Value(keyLevel));
        spec.options.set("premultiplied_fill", json::Value(nextKeyPremultiplied));
        nextKeying.clear();
      }
      nextKeyPremultiplied = false;
      options.outputs.push_back(spec);
      options.given.outputs = true;
      continue;
    }

    if (argument.rfind("--port", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      options.control.httpPort = std::atoi(text.c_str());
      continue;
    }
    if (argument.rfind("--bind", 0) == 0) {
      if (!needsValue(options.control.httpBind)) return false;
      continue;
    }
    if (argument.rfind("--token", 0) == 0) {
      if (!needsValue(options.control.httpToken)) return false;
      continue;
    }
    if (argument.rfind("--osc-port", 0) == 0) {
      std::string text;
      if (!needsValue(text)) return false;
      options.control.oscPort = std::atoi(text.c_str());
      continue;
    }
    // Exact match for the switch, prefix for the one that takes a value —
    // the same split every other pair here uses, so --name=Stage-1 works.
    if (argument == "--no-mdns") {
      options.control.mdnsEnabled = false;
      continue;
    }
    if (argument.rfind("--name", 0) == 0) {
      if (!needsValue(options.control.instanceName)) return false;
      continue;
    }

    if (argument == "--open") {
      options.openControlPage = true;
      continue;
    }
    if (argument == "--no-open") {
      options.openControlPage = false;
      continue;
    }
    if (argument == "--no-tray") {
      options.wantTray = false;
      continue;
    }

    // CEF and Chromium switches pass straight through; they are consumed from
    // the command line CEF builds for itself.
    if (argument.rfind("--", 0) == 0) {
      continue;
    }

    // LaunchServices prepends a process serial number on some launch paths.
    // It is not ours, it carries one dash rather than two so it misses the
    // pass-through above, and rejecting it would make the app fail to start
    // from Finder on exactly the machines that send it.
    if (argument.rfind("-psn_", 0) == 0) {
      continue;
    }

    std::fprintf(stderr, "unexpected argument '%s' (try --help)\n", argument.c_str());
    return false;
  }

  return true;
}

/// Puts the preview output at the front of the list if it is wanted and not
/// already there.
///
/// Called after the settings file has been merged rather than during parsing: a
/// saved configuration carries its own outputs, and inserting a second preview
/// would leave two of them fighting over one name.
void ensurePreview(Options& options) {
  if (!options.wantPreview) {
    return;
  }
  const bool present =
      std::any_of(options.outputs.begin(), options.outputs.end(),
                  [](const OutputSpec& spec) { return spec.kind == "preview"; });
  if (present) {
    return;
  }
  OutputSpec preview;
  preview.kind = "preview";
  preview.name = "preview";
  // 1/4 scale: enough to see a graphic is present and framed, cheap to move.
  preview.options.set("factor", json::Value(4));
  options.outputs.insert(options.outputs.begin(), preview);
}

/// Fills in whatever the command line left alone from a saved settings file.
///
/// Deliberately one-directional: the file never overrides an explicit flag. A
/// a supervisor passing --port and --headless must not have those undone by
/// whatever the last operator happened to save.
void applySavedSettings(Options& options) {
  if (!options.useSavedSettings) {
    return;
  }
  const std::string path = options.settingsPath.empty()
                               ? settings::defaultPath()
                               : options.settingsPath;
  std::string error;
  const auto file = settings::load(path, &error);
  if (!file) {
    // Absent is the normal case on a first run, so this is not a warning.
    diag::debug("settings: not loading %s: %s", path.c_str(), error.c_str());
    return;
  }
  if (file->sources.empty()) {
    diag::warn("settings: %s has no sources", path.c_str());
    return;
  }

  const SourceConfig& saved = file->sources.front();
  if (!options.given.url) options.url = saved.url;
  if (!options.given.format) options.format = saved.format;
  if (!options.given.matrix) options.matrix = saved.matrix;
  if (!options.given.pacing) {
    options.pacing = saved.externalPacing
                         ? BrowserSource::Pacing::kExternalBeginFrame
                         : BrowserSource::Pacing::kInternalTimer;
  }
  if (!options.given.interactive) {
    options.interactive = saved.interactiveByDefault;
  }
  if (!options.given.popups) {
    options.popupPolicy = saved.popupPolicy == "block"
                              ? RenderClient::PopupPolicy::kBlock
                              : RenderClient::PopupPolicy::kNavigateInPlace;
  }
  if (!options.given.outputs) {
    options.outputs.clear();
    for (const auto& output : saved.outputs) {
      options.outputs.push_back(outputSpecFromConfig(output));
    }
  }
  // --no-audio is a refusal, so it wins either way round.
  options.audio = options.audio && saved.audioEnabled;
  diag::info("settings: loaded %s", path.c_str());
}

/// Decides what actually gets started: one source from the flags, or a whole set
/// from --config.
///
/// The two are deliberately mutually exclusive rather than merged. Merging would
/// mean answering "which source does a bare --url mean?" for a file that
/// describes four of them, and every answer to that is a guess the operator
/// cannot see. Refusing is one line in a terminal; guessing wrong is the wrong
/// page on air.
///
/// Returns false with `error` set if the two were combined or the file will not
/// load.
bool resolveSources(Options& options, std::string& error) {
  if (options.configPath.empty()) {
    SourceConfig source;
    source.id = "main";
    source.url = options.url;
    source.format = options.format;
    source.audioEnabled = options.audio;
    source.matrix = options.matrix;
    source.externalPacing =
        options.pacing == BrowserSource::Pacing::kExternalBeginFrame;
    source.interactiveByDefault = options.interactive;
    source.popupPolicy = options.popupPolicy == RenderClient::PopupPolicy::kBlock
                             ? "block"
                             : "navigate";
    // ensurePreview() has already put one in options.outputs if it was wanted,
    // so asking for a second here would duplicate it.
    source.wantPreview = false;
    for (const auto& spec : options.outputs) {
      source.outputs.push_back(outputConfigFromSpec(spec));
    }
    options.sources.sources.push_back(source);
    return true;
  }

  const bool sourceFlagsGiven = options.given.url || options.given.format ||
                                options.given.matrix || options.given.pacing ||
                                options.given.interactive ||
                                options.given.popups || options.given.outputs;
  if (sourceFlagsGiven) {
    error =
        "--config describes the sources, so it cannot be combined with --url, "
        "--format, --matrix, --pacing, --interactive, --popups or an output "
        "flag. Put those in the file instead.";
    return false;
  }

  std::string loadError;
  const auto file = settings::load(options.configPath, &loadError);
  if (!file) {
    error = "cannot read " + options.configPath + ": " + loadError;
    return false;
  }
  if (file->sources.empty()) {
    error = options.configPath + " describes no sources";
    return false;
  }

  options.sources = *file;
  for (auto& source : options.sources.sources) {
    // The file may leave the preview out; the control page needs one to show
    // anything, and an operator who cannot see a source cannot fix it.
    if (options.wantPreview) {
      source.ensurePreview();
    }
  }
  // The control surface belongs to the process, not to a source, so a --port or
  // --token on the command line still wins over the file — the same rule the
  // settings file follows. Comparing against the defaults is how "not given" is
  // detected here; the flags that have a `given` bit use that instead.
  if (options.control.httpPort == 7654) {
    options.control.httpPort = options.sources.httpPort;
  }
  if (options.control.httpBind == "127.0.0.1") {
    options.control.httpBind = options.sources.httpBind;
  }
  if (options.control.httpToken.empty()) {
    options.control.httpToken = options.sources.httpToken;
  }
  if (options.control.oscPort == 7655) {
    options.control.oscPort = options.sources.oscPort;
  }
  if (options.control.oscBind == "0.0.0.0") {
    options.control.oscBind = options.sources.oscBind;
  }
  // --no-osc is a refusal, so it wins either way round.
  options.control.oscEnabled = options.control.oscEnabled && options.sources.oscEnabled;
  if (options.control.instanceName.empty()) {
    options.control.instanceName = options.sources.instanceName;
  }
  // --no-mdns is a refusal too, and for the same reason: a network where
  // multicast is forbidden does not become one where it is allowed because a
  // config file says so.
  options.control.mdnsEnabled =
      options.control.mdnsEnabled && options.sources.mdnsEnabled;
  return true;
}


std::atomic<bool> g_quitRequested{false};

/// What the first half of a shutdown acts on. Set by main() on the UI thread
/// before the message loop runs, and only read there, by beginShutdown().
weblinked::ControlApi* g_control = nullptr;
weblinked::SourceManager* g_sources = nullptr;

/// The shutdown step in progress, for the deadline to name if one never ends.
std::atomic<const char*> g_shutdownStep{"waiting for the UI thread"};

/// How long an orderly shutdown may take before the process leaves without the
/// rest of it. A clean one takes about a second, CefShutdown included.
constexpr int kShutdownDeadlineSeconds = 10;

/// Set once every output is closed and the control API is down: from then on,
/// leaving early costs nothing a receiver or a fleet list can see.
std::atomic<bool> g_withdrawn{false};

void shutdownStep(const char* step) {
  g_shutdownStep.store(step);
  weblinked::diag::info("shutdown: %s", step);
}

/// UI thread. Begins an orderly shutdown.
///
/// Everything the network can see is withdrawn *here*, before the loop is
/// asked to quit, because nothing guarantees that it returns once asked: on
/// Linux CefRunMessageLoop() never returns at all (docs/04-verification.md
/// section 29), and on macOS a launch on 2026-09-30 logged the signal and then
/// nothing for over an hour (section 37). The SIGTERM handler exists to withdraw
/// the NDI senders and the mDNS record, so that is done first, while it can
/// still be done: the control API and its advertisement go, then every output.
///
/// The offscreen browsers are *not* closed here — their destruction would then
/// never be pumped and CefShutdown() would wait for them forever. halt() leaves
/// them alone; engine.stop(), after the loop returns, closes them as before.
void beginShutdown() {
  // The icon first, so it goes when the operator asks rather than lingering.
  shutdownStep("removing the menu bar item");
  weblinked::removeTray();
  if (g_control != nullptr) {
    shutdownStep("stopping the control API and withdrawing its mDNS record");
    g_control->stop();
  }
  if (g_sources != nullptr) {
    shutdownStep("closing every output");
    g_sources->halt();
  }
  g_withdrawn.store(g_control != nullptr && g_sources != nullptr);
  shutdownStep("quitting the message loop");
  CefQuitMessageLoop();
}

void requestQuit(int) {
  // A second signal means whoever sent it is done waiting. Only async-signal-
  // safe calls here: an atomic exchange, then _exit.
  if (g_quitRequested.exchange(true)) {
    _exit(1);
  }
  // Only a flag: the watchdog below does the real work, because CefPostTask is
  // not something to call from a signal handler.
}

/// Turns SIGINT and SIGTERM into an orderly shutdown, and makes sure one ends.
///
/// This matters more than it looks for a headless renderer. Without it, a
/// `kill` or a Ctrl-C tears the process down without destroying the NDI and OMT
/// senders or releasing the SDI device — which leaves a stale source advertised
/// on the network that receivers keep trying to connect to, and a card that the
/// next application cannot claim. Learned by doing exactly that during
/// verification and then wondering why nothing could discover the next run.
///
/// And an orderly shutdown that never finishes is worse than none: the process
/// holds its port, so the next start refuses, and whatever sent the signal —
/// systemd, Docker, the Resolume plugin, an operator — is left with a process
/// that says it is exiting. So once the quit is posted this thread gives it
/// kShutdownDeadlineSeconds, then names the step it stuck in and leaves.
void installSignalHandlers() {
  std::signal(SIGINT, requestQuit);
  std::signal(SIGTERM, requestQuit);
#if !defined(_WIN32)
  // A control page left open in a closed terminal should not kill the output.
  std::signal(SIGHUP, SIG_IGN);
  // Writing to a socket whose peer has gone must not be fatal.
  std::signal(SIGPIPE, SIG_IGN);
#endif

  std::thread([] {
    while (!g_quitRequested.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    weblinked::diag::info("shutdown requested by signal");
    // Must run on the UI thread.
    CefPostTask(TID_UI, base::BindOnce(&beginShutdown));

    // Nothing to wait for on success: main() returns and takes this thread
    // with it.
    std::this_thread::sleep_for(std::chrono::seconds(kShutdownDeadlineSeconds));
    const bool withdrawn = g_withdrawn.load();
    const char* step = g_shutdownStep.load();
    if (withdrawn) {
      weblinked::diag::warn(
          "shutdown: still '%s' after %d s — outputs and the control API are "
          "already down, so exiting without the rest",
          step, kShutdownDeadlineSeconds);
    } else {
      weblinked::diag::error(
          "shutdown: still '%s' after %d s, before every output was closed — "
          "exiting anyway; an NDI source may linger until receivers time it out",
          step, kShutdownDeadlineSeconds);
    }
    std::fprintf(stderr, "WebLinked: shutdown stuck at '%s' — exiting\n", step);
    // _exit, not exit: whatever is stuck may be holding a lock a static
    // destructor or an atexit handler would need.
    _exit(withdrawn ? 0 : 1);
  }).detach();
}

json::Value describeOptions(const Options& options) {
  json::Value value = json::Value::object();
  value.set("url", json::Value(options.url));
  value.set("format", json::Value(options.format.toString()));
  value.set("audio", json::Value(options.audio));
  value.set("http_bind", json::Value(options.control.httpBind));
  value.set("http_port", json::Value(options.control.httpPort));
  // Named so the diag module's redaction catches it.
  value.set("http_token", json::Value(options.control.httpToken));
  value.set("osc_port", json::Value(options.control.oscPort));
  value.set("mdns", json::Value(options.control.mdnsEnabled));
  value.set("name", json::Value(options.control.instanceName));
  value.set("interactive", json::Value(options.interactive));
  value.set("popups",
            json::Value(options.popupPolicy == RenderClient::PopupPolicy::kBlock
                            ? "block"
                            : "navigate"));
  json::Value outputs = json::Value::array();
  for (const auto& spec : options.outputs) {
    json::Value entry = json::Value::object();
    entry.set("kind", json::Value(spec.kind));
    entry.set("name", json::Value(spec.name));
    outputs.push(entry);
  }
  value.set("outputs", outputs);
  return value;
}

}  // namespace

int main(int argc, char** argv) {
#if defined(__APPLE__)
  // Must happen before any other CEF call: nothing links against the framework,
  // so until this succeeds none of the CEF symbols exist.
  CefScopedLibraryLoader libraryLoader;
  if (!libraryLoader.LoadInMain()) {
    std::fprintf(stderr,
                 "Could not load the Chromium Embedded Framework.\n"
                 "The app bundle is incomplete — see docs/02-building.md.\n");
    return 1;
  }
#endif

#if defined(__APPLE__)
  // Before anything else touches NSApp. See mac_application.mm.
  weblinked::installMacApplication();
  weblinked::disableAppNap();
#endif

  // CefMainArgs is one of the few genuinely different shapes across platforms:
  // POSIX takes the command line, Windows takes the module handle and reads its
  // own command line from the OS.
#if defined(_WIN32)
  CefMainArgs mainArgs(::GetModuleHandle(nullptr));
#else
  CefMainArgs mainArgs(argc, argv);
#endif

#if !defined(__APPLE__)
  // On Windows and Linux this binary is also every subprocess. A non-negative
  // result means we were a subprocess and have finished.
  {
    CefRefPtr<weblinked::BrowserApp> subprocessApp(new weblinked::BrowserApp());
    const int exitCode = CefExecuteProcess(mainArgs, subprocessApp, nullptr);
    if (exitCode >= 0) {
      return exitCode;
    }
  }
#endif

  Options options;
  options.format = *VideoFormat::parse("1080p50");
  // Set before parsing so that --no-open can turn it back off again.
  options.openControlPage = launchedWithNoArguments(argc, argv);
  bool shouldExit = false;
  if (!parseArguments(argc, argv, options, shouldExit)) {
    return 2;
  }
  if (shouldExit) {
    return 0;
  }

  weblinked::diag::Options diagOptions;
  diagOptions.appName = "WebLinked";
  diagOptions.envPrefix = "WEBLINKED";
  diagOptions.version = WEBLINKED_VERSION;
  diagOptions.defaultLevel = options.verbose ? weblinked::diag::Level::kDebug
                                             : weblinked::diag::Level::kInfo;
  // Installed after CefInitialize instead — Chromium would replace it. See
  // installSignalHandlers() below for the same trap.
  diagOptions.installCrashHandler = false;
  weblinked::diag::init(diagOptions);

  // After logging is up, so a settings file that will not parse says so
  // somewhere an operator can find it; before the config is recorded, so a
  // crash report describes what is actually running.
  // --config is more specific than the saved settings file, and reading both
  // would mean a source from one and a raster from the other.
  if (options.configPath.empty()) {
    applySavedSettings(options);
    ensurePreview(options);
  }
  std::string sourceError;
  if (!resolveSources(options, sourceError)) {
    weblinked::diag::error("%s", sourceError.c_str());
    std::fprintf(stderr, "%s\n", sourceError.c_str());
    return 1;
  }
  weblinked::diag::setConfig(describeOptions(options));

  // Before CefInitialize, because a control port already in use almost always
  // means another WebLinked is running — and that same clash reaches Chromium's
  // profile lock first, where it becomes a dialog about a profile that cannot
  // be loaded rather than a sentence about a port.
  if (!weblinked::HttpServer::portAvailable(options.control.httpBind,
                                            options.control.httpPort)) {
    const std::string message =
        "control port " + std::to_string(options.control.httpPort) + " on " +
        options.control.httpBind +
        " is already in use — another WebLinked is probably running. Quit it, "
        "or give this one --port.";
    weblinked::diag::error("%s", message.c_str());
    std::fprintf(stderr, "%s\n", message.c_str());
    return 1;
  }

  // Chromium keeps one lock per profile directory and refuses to start a second
  // browser process in the same one. --cache names a profile explicitly, so it
  // serves as both the root and the persistent cache; without it each instance
  // gets a directory of its own and storage stays in memory.
  const std::string rootCachePath =
      options.cachePath.empty()
          ? weblinked::settings::profileDirectory(options.control.httpPort)
          : options.cachePath;
  std::error_code cacheError;
  std::filesystem::create_directories(rootCachePath, cacheError);
  if (cacheError) {
    const std::string message = "cannot create the profile directory " +
                                rootCachePath + ": " + cacheError.message();
    weblinked::diag::error("%s", message.c_str());
    std::fprintf(stderr, "%s\n", message.c_str());
    return 1;
  }

  CefSettings settings;
  weblinked::configureCefSettings(settings, rootCachePath, options.cachePath,
                                  options.verbose);

  CefRefPtr<weblinked::BrowserApp> app(new weblinked::BrowserApp());
  if (!CefInitialize(mainArgs, settings, app, nullptr)) {
    weblinked::diag::error("CefInitialize failed");
    std::fprintf(stderr, "CefInitialize failed — see %s\n",
                 weblinked::diag::logFilePath().c_str());
    return 1;
  }

  // *After* CefInitialize, not before. Chromium installs its own SIGTERM and
  // SIGINT handlers during initialisation, so anything registered earlier is
  // silently replaced — the process still dies on `kill`, it just skips our
  // orderly shutdown, which is exactly the failure this is here to prevent.
  installSignalHandlers();
  weblinked::diag::installCrashHandler();

  weblinked::SourceManager sources;
  weblinked::SourceManager::Options managerOptions;
  managerOptions.cachePath = options.cachePath;

  std::string error;
  if (!sources.start(options.sources, managerOptions, error)) {
    weblinked::diag::error("no source could be started: %s", error.c_str());
    std::fprintf(stderr, "%s\n", error.c_str());
    CefShutdown();
    return 1;
  }
  if (!error.empty()) {
    // Some sources came up and some did not. Worth saying out loud on the
    // terminal as well as in the log: the operator is about to see fewer feeds
    // than they asked for, and silence would make that look like a bug here.
    std::fprintf(stderr, "warning: %s\n", error.c_str());
  }

  weblinked::ControlApi control(&sources);
  options.control.settingsPath = options.settingsPath;
  if (!control.start(options.control, error)) {
    weblinked::diag::error("control surface failed to start: %s", error.c_str());
    std::fprintf(stderr, "%s\n", error.c_str());
    sources.stop();
    CefShutdown();
    return 1;
  }

  if (options.sources.sources.size() == 1) {
    std::printf("WebLinked %s — %s at %s\n", WEBLINKED_VERSION,
                options.sources.sources.front().url.c_str(),
                options.sources.sources.front().format.toString().c_str());
  } else {
    std::printf("WebLinked %s — %zu sources\n", WEBLINKED_VERSION,
                sources.size());
    for (const auto& source : options.sources.sources) {
      std::printf("  %-12s %s at %s\n", source.id.c_str(), source.url.c_str(),
                  source.format.toString().c_str());
    }
  }
  std::printf("Control: %s\n", control.controlUrl().c_str());
  std::printf("Log:     %s\n", weblinked::diag::logFilePath().c_str());

  // Only once the server is actually listening, so the page the browser asks
  // for is there to answer rather than racing the bind.
  if (options.openControlPage) {
    weblinked::diag::info("opening the control page in the default browser");
    weblinked::openInDefaultBrowser(control.controlUrl());
  }

  // A menu-bar item, where there is a menu bar. Not a window and not a browser:
  // see the comment on installTray() for why this does not reintroduce the
  // runtime-style crash that took the operator window out.
  //
  // After CefInitialize so NSApp is fully stood up, and on this thread because
  // it is the main one. The status callback runs on the UI thread when the menu
  // opens, so it only reads SourceManager::size(). That takes the source
  // table's lock, which is only ever held to copy a pointer — never across a
  // call into an engine — so a wedged output cannot stall the UI thread, and
  // every browser with it, through here (issue #12).
  bool trayInstalled = false;
  if (options.wantTray) {
    weblinked::TrayOptions tray;
    tray.appName = "WebLinked";
    tray.version = WEBLINKED_VERSION;
    tray.controlUrl = control.controlUrl();
    tray.status = [&sources] {
      const size_t count = sources.size();
      return std::to_string(count) +
             (count == 1 ? std::string(" source") : std::string(" sources"));
    };
    // Exactly what SIGTERM does, by the same route: set the flag and let the
    // watchdog post to the UI thread. Calling CefQuitMessageLoop() straight
    // from a menu action would quit the loop from inside AppKit's own menu
    // tracking, which is the one place it is not safe to unwind from.
    tray.quit = [] { g_quitRequested.store(true); };
    trayInstalled = weblinked::installTray(tray);
  }

#if defined(__APPLE__)
  // NDI and OMT are found by mDNS and sent across the network, and macOS drops
  // both until Local Network is allowed. Returns at once and asks from a thread
  // of its own, so a prompt nobody answers holds up no output. The camera and
  // microphone are not asked for here: only a page that wants them needs them.
  const swp_request localNetwork = {
      SWP_LOCAL_NETWORK,
      "Without it, WebLinked cannot send NDI or OMT to other machines, or "
      "announce its control page to them.",
      nullptr, nullptr};
  swp_check_at_launch(&localNetwork, 1);
#endif

  // No window is ever created here. This process is a render host and a control
  // server; the operator's view is a browser pointed at the address above, put
  // one click away by the menu bar item just installed.
  //
  // It used to open the control page in a CEF window of its own. That could not
  // work: every source browser is windowless, windowless always means Alloy
  // runtime style, and a windowed browser defaults to Chrome style — so the
  // process ran two runtime styles at once, the GPU process segfaulted on
  // startup, and the window came up correctly sized and completely empty. It
  // also never had a menu bar, so it could not be quit from one.
  //
  // Blocks until beginShutdown() quits it. Everything else runs on its own
  // thread: the engine's clock, the HTTP connections, the OSC receiver.
  g_control = &control;
  g_sources = &sources;
  CefRunMessageLoop();
  shutdownStep("message loop returned; closing browsers");
  // beginShutdown() normally did these already; each is safe to repeat, and
  // they still matter if the loop ended some other way.
  if (trayInstalled) {
    weblinked::removeTray();
  }
  control.stop();
  sources.stop();
  g_control = nullptr;
  g_sources = nullptr;
  shutdownStep("shutting Chromium down");
  CefShutdown();
  g_shutdownStep.store("exiting");
  weblinked::diag::info("WebLinked exiting cleanly");
  weblinked::diag::shutdown();
  return 0;
}
