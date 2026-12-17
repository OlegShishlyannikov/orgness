#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "test_temp_dir.hpp"

#include "ftxui-kitty/screen/screen.hpp"
#include "ftxui-org/media.hpp"
#include "ftxui-org/org_view.hpp"
#include "ftxui-org/syntax.hpp"
#include "org/document.hpp"
#include "org/parser.hpp"

using namespace ftxui_org;

namespace {

bool WaitUntil(const std::function<bool()>& pred, int timeout_ms = 3000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  return pred();
}

}  // namespace

TEST_CASE("ComputeFitDimensions preserves aspect ratio and clamps bounds",
          "[ftxui-org][media]") {
  // Small image fits at native 1:1 size without upscaling.
  const auto native = ComputeFitDimensions(80, 60, 10, 20, 80, 16, 0);
  CHECK(native.width_px == 80);
  CHECK(native.height_px == 60);
  CHECK(native.cols == 8);
  CHECK(native.rows == 3);

  // Large 16:9 image scales down inside max_rows (10 * 20 = 200 px tall).
  const auto fit = ComputeFitDimensions(1920, 1080, 10, 20, 80, 10, 0);
  CHECK(fit.height_px == 200);
  CHECK(fit.width_px >= 352);
  CHECK(fit.width_px <= 358);
  CHECK(fit.width_px % 2 == 0);
  CHECK(fit.height_px % 2 == 0);
  CHECK(fit.rows == 10);

  // Explicit #+ATTR_ORG: :width scales to requested pixels within bounds.
  const auto attr = ComputeFitDimensions(100, 100, 10, 20, 80, 40, 240);
  CHECK(attr.width_px == 240);
  CHECK(attr.height_px == 240);
  CHECK(attr.cols == 24);
  CHECK(attr.rows == 12);

  // Zero cell sizes fall back safely to 10x20.
  const auto fallback = ComputeFitDimensions(100, 40, 0, 0, 500, 500, 0);
  CHECK(fallback.cols == 10);
  CHECK(fallback.rows == 2);
}

TEST_CASE("OrgSyntax reads #+ATTR_ORG :width onto file links",
          "[ftxui-org][media][syntax]") {
  OrgSyntax syntax;
  const OrgSnapshot& snap = syntax.Parse(
      "* Node\n"
      "#+ATTR_ORG: :width 320px\n"
      "[[file:shot.png]]\n"
      "\n"
      "[[file:plain.png]]\n"
      "\n"
      "#+ATTR_ORG: :width 50%\n"
      "[[file:pct.png]]\n");

  REQUIRE(snap.links.size() == 3);
  CHECK(snap.links[0].target == "file:shot.png");
  CHECK(snap.links[0].attr_width_px == 320);
  CHECK(snap.links[1].target == "file:plain.png");
  CHECK(snap.links[1].attr_width_px == 0);
  CHECK(snap.links[2].target == "file:pct.png");
  CHECK(snap.links[2].attr_width_px == 0);
}

TEST_CASE("OrgViewModel inserts sliced media rows, skips on arrows, and folds",
          "[ftxui-org][media][view]") {
  auto dummy = ftxui::MakeKittyRGBA(40, 60, std::vector<uint8_t>(40 * 60 * 4, 255));
  std::unordered_set<std::string> last_vis;
  bool toggled_play = false;
  double sought = 0.0;

  MediaHooks hooks;
  hooks.is_media_link = [](const LinkSpan& l) {
    return IsSupportedMediaPath(l.target);
  };
  hooks.resolve = [&](const LinkSpan&, int, int) {
    ResolvedMedia res;
    res.image = dummy;
    res.cols = 4;
    res.rows = 3;
    res.is_animated = true;
    res.status_suffix = "0:01/0:05";
    return res;
  };
  hooks.on_visible_changed = [&](const std::unordered_set<std::string>& v) {
    last_vis = v;
  };
  hooks.on_toggle_play = [&](const LinkSpan&) { toggled_play = true; };
  hooks.on_seek = [&](const LinkSpan&, double d) { sought += d; };

  OrgViewModel view;
  view.SetMediaHooks(hooks);
  view.SetSource(
      "* Media\n"
      "[[file:clip.mp4]]\n"
      "After line\n");

  // 3 text lines + 3 synthetic media rows = 6 visual rows.
  REQUIRE(view.TotalVisualRows(40) == 6);
  CHECK(view.Rows(40)[2].media_row == 0);
  CHECK(view.Rows(40)[4].media_row == 2);

  // Move from headline (0) -> link line (1) -> straight over media to "After line" (5).
  view.MoveCursor(1, 40, 10);
  CHECK(view.CursorSourceLine() == 1);
  view.MoveCursor(1, 40, 10);
  CHECK(view.CursorSourceLine() == 2);
  view.MoveCursor(-1, 40, 10);
  CHECK(view.CursorSourceLine() == 1);

  // Render partially scrolled so only media_row 1..2 are inside the viewport.
  view.SetScrollY(3, 40, 2);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(40),
                                      ftxui::Dimension::Fixed(2));
  auto el = view.Render(40, 2, true);
  ftxui::Render(screen, el);
  CHECK(last_vis.contains("file:clip.mp4"));

  std::string followed;
  OrgViewCallbacks cbs;
  cbs.on_follow_link = [&](const LinkSpan& link) { followed = link.target; };
  CHECK(view.ActivateAtCursor(cbs));
  CHECK(followed == "file:clip.mp4");
  CHECK_FALSE(toggled_play);
  CHECK(view.TogglePlayMediaAtCursor());
  CHECK(toggled_play);
  CHECK(view.SeekMediaAtCursor(5.0));
  CHECK(sought == 5.0);

  // Local media fold removes the 3 virtual rows.
  CHECK(view.ToggleFoldAtCursor());
  CHECK(view.IsMediaFoldedAtLine(1));
  CHECK(view.TotalVisualRows(40) == 3);

  // Unfold, then disable globally.
  CHECK(view.ToggleFoldAtCursor());
  CHECK(view.TotalVisualRows(40) == 6);
  view.SetInlineMediaEnabled(false);
  CHECK(view.TotalVisualRows(40) == 3);
  CHECK(last_vis.empty());
}

TEST_CASE("MediaManager decodes static PNG and autoplaying looped MP4 via FFmpeg",
          "[ftxui-org][media][ffmpeg]") {
  orgness::test::ScopedTempDir tmp_guard("media");
  const auto& tmp = tmp_guard.path;
  const auto png_path = tmp / "sample.png";
  const auto gif_path = tmp / "anim.gif";
  const auto mp4_path = tmp / "clip.mp4";

  const std::string gen_png =
      "ffmpeg -loglevel error -y -f lavfi -i color=c=red:s=64x48:d=1 -frames:v 1 '" +
      png_path.string() + "'";
  const std::string gen_gif =
      "ffmpeg -loglevel error -y -f lavfi -i testsrc=size=64x48:rate=20:duration=0.6 '" +
      gif_path.string() + "'";
  const std::string gen_mp4 =
      "ffmpeg -loglevel error -y -f lavfi -i testsrc=size=64x48:rate=20:duration=1.0 "
      "-f lavfi -i sine=frequency=440:sample_rate=48000:duration=1.0 "
      "-c:v libx264 -pix_fmt yuv420p -c:a aac -shortest '" +
      mp4_path.string() + "'";
  REQUIRE(std::system(gen_png.c_str()) == 0);
  REQUIRE(std::system(gen_gif.c_str()) == 0);
  REQUIRE(std::system(gen_mp4.c_str()) == 0);

  std::atomic<int> wakeups{0};
  MediaManager mgr(tmp, [&] { wakeups.fetch_add(1); });
  mgr.SetCellSizeOverride(8, 16);

  auto make_file_link = [](int line, std::string target) {
    LinkSpan l;
    l.line = line;
    l.kind = LinkKind::File;
    l.target = std::move(target);
    return l;
  };

  // Missing file reports missing immediately without crashing.
  LinkSpan missing_link = make_file_link(0, "file:nope.png");
  CHECK(mgr.Resolve(missing_link, 80, 16).missing);

  // Static PNG decodes into RGBA with is_animated == false.
  LinkSpan png_link = make_file_link(1, "file:sample.png");
  mgr.Resolve(png_link, 80, 16);
  ResolvedMedia png_res;
  REQUIRE(WaitUntil([&] {
    mgr.PumpPendingFrames();
    png_res = mgr.Resolve(png_link, 80, 16);
    return png_res.image != nullptr;
  }));
  CHECK_FALSE(png_res.is_animated);
  CHECK(png_res.image->width_px == 64);
  CHECK(png_res.image->height_px == 48);
  CHECK(png_res.image->bytes.size() == 64u * 48u * 4u);
  CHECK(png_res.image->bytes[0] > 200);  // Red channel.

  // Animated MP4 decodes, advances frames while visible, and stops when hidden.
  LinkSpan mp4_link = make_file_link(2, "file:clip.mp4");
  mgr.Resolve(mp4_link, 80, 16);
  ResolvedMedia mp4_res;
  REQUIRE(WaitUntil([&] {
    mgr.PumpPendingFrames();
    mp4_res = mgr.Resolve(mp4_link, 80, 16);
    return mp4_res.image != nullptr && mp4_res.is_animated;
  }));
  CHECK(mp4_res.has_audio);
  CHECK(mp4_res.muted);
  CHECK(mp4_res.status_suffix.find("muted") != std::string::npos);

  const uint64_t rev_start = mp4_res.image->revision;
  mgr.OnVisibleChanged({"file:clip.mp4"});
  REQUIRE(WaitUntil([&] {
    mgr.PumpPendingFrames();
    return mgr.Resolve(mp4_link, 80, 16).image->revision >= rev_start + 2;
  }));

  // Unmuting enables audio decode/sync (tested headlessly under SDL dummy driver).
  mgr.ToggleMute(mp4_link);
  CHECK_FALSE(mgr.Resolve(mp4_link, 80, 16).muted);
  const uint64_t rev_unmuted = mgr.Resolve(mp4_link, 80, 16).image->revision;
  REQUIRE(WaitUntil([&] {
    mgr.PumpPendingFrames();
    return mgr.Resolve(mp4_link, 80, 16).image->revision > rev_unmuted;
  }));
  mgr.ToggleMute(mp4_link);
  CHECK(mgr.Resolve(mp4_link, 80, 16).muted);

  // Pausing stops frame advancement; seeking still emits a fresh frame while paused.
  mgr.TogglePlay(mp4_link);
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  mgr.PumpPendingFrames();
  const uint64_t rev_paused = mgr.Resolve(mp4_link, 80, 16).image->revision;
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  mgr.PumpPendingFrames();
  CHECK(mgr.Resolve(mp4_link, 80, 16).image->revision == rev_paused);

  mgr.Seek(mp4_link, 0.5);
  REQUIRE(WaitUntil([&] {
    mgr.PumpPendingFrames();
    return mgr.Resolve(mp4_link, 80, 16).image->revision > rev_paused;
  }));

  // Animated GIF is also recognized as animated.
  LinkSpan gif_link = make_file_link(3, "file:anim.gif");
  mgr.Resolve(gif_link, 80, 16);
  REQUIRE(WaitUntil([&] {
    mgr.PumpPendingFrames();
    const auto r = mgr.Resolve(gif_link, 80, 16);
    return r.image != nullptr && r.is_animated;
  }));

  mgr.OnVisibleChanged({});
  mgr.Shutdown();
}

TEST_CASE("Artifact attach helpers copy uniquely, reuse in-place, and validate PNG",
          "[org][media][artifacts]") {
  using namespace orgness::org;
  orgness::test::ScopedTempDir tmp_guard("artifacts");
  const auto& tmp = tmp_guard.path;
  const auto session = tmp / "notes.org";
  const auto src = tmp / "shot.png";
  const std::string fake_png = std::string("\x89PNG\r\n\x1a\n", 8) + "payload";
  {
    std::ofstream out(src, std::ios::binary);
    out << fake_png;
  }

  const auto a1 = AttachFileToArtifacts(session, "'" + src.string() + "'");
  CHECK(a1.error.empty());
  CHECK(a1.relative_link == "file:notes.artifacts/shot.png");

  // Second attach of external file with same name disambiguates to shot-2.png.
  const auto a2 = AttachFileToArtifacts(session, src.string());
  CHECK(a2.relative_link == "file:notes.artifacts/shot-2.png");

  // Attaching the file already inside notes.artifacts/ reuses it without duplicating.
  const auto existing = tmp / "notes.artifacts" / "shot.png";
  const auto a3 = AttachFileToArtifacts(session, existing.string());
  CHECK(a3.relative_link == "file:notes.artifacts/shot.png");

  // Clipboard PNG helper rejects invalid bytes and writes valid PNGs.
  CHECK_FALSE(WriteClipboardPngToArtifacts(session, "not a png").error.empty());
  const auto clip = WriteClipboardPngToArtifacts(session, fake_png);
  CHECK(clip.error.empty());
  CHECK(clip.relative_link.starts_with("file:notes.artifacts/clip-"));

  OrgDocument doc = ParseOrg("* USER Demo\n:PROPERTIES:\n:ID: u1\n:END:\nHello\n");
  CHECK(AppendNodeLine(doc, "u1", "[[" + a1.relative_link + "]]") == "u1");
  CHECK(doc.raw_source.find("[[file:notes.artifacts/shot.png]]") !=
        std::string::npos);

  std::filesystem::remove_all(tmp);
}
