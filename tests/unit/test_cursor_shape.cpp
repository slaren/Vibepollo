/**
 * @file tests/unit/test_cursor_shape.cpp
 * @brief Test src/cursor_shape.cpp against the wire format the client parses.
 */

#include "src/cursor_shape.h"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
  using namespace cursor_shape;

  /// A snapshot as a capture backend hands it over: ARGB8888, rows top to bottom.
  snapshot_t snapshot_of(std::uint32_t width, std::uint32_t height, std::uint8_t alpha = 0xFF) {
    snapshot_t snapshot;
    snapshot.visible = true;
    snapshot.x = 100;
    snapshot.y = 50;
    snapshot.image_width = width;
    snapshot.image_height = height;
    snapshot.drawn_width = width;
    snapshot.drawn_height = height;
    std::vector<std::uint8_t> argb(std::size_t {width} * height * 4);
    for (std::size_t i = 0; i + 3 < argb.size(); i += 4) {
      argb[i] = 0x30;  // blue
      argb[i + 1] = 0x20;  // green
      argb[i + 2] = 0x10;  // red
      argb[i + 3] = alpha;
    }
    snapshot.argb = std::make_shared<const std::vector<std::uint8_t>>(std::move(argb));
    snapshot.premultiplied = false;
    // A different bitmap is a different serial, as a capture backend reports it.
    snapshot.serial = (std::uint64_t {width} << 32) | (std::uint64_t {height} << 8) | alpha;
    return snapshot;
  }

  /// Sends everything the session has queued, returning the payloads.
  std::vector<std::vector<std::uint8_t>> collect(session_t &session) {
    std::vector<std::vector<std::uint8_t>> sent;
    session.drain([&sent](const std::string_view &payload) {
      sent.emplace_back(payload.begin(), payload.end());
    });
    return sent;
  }

  std::uint32_t id_of(const std::vector<std::uint8_t> &payload) {
    return std::uint32_t {payload[4]} | (std::uint32_t {payload[5]} << 8) | (std::uint32_t {payload[6]} << 16) |
           (std::uint32_t {payload[7]} << 24);
  }
}  // namespace

TEST(CursorShapeRequest, DecodesTheRequestTheClientSends) {
  // The desktop client sends [1, enabled, 96, 0] and the Android client the same shape.
  const auto enable = parse_request(std::string_view {"\x01\x01\x60\x00", 4});
  ASSERT_TRUE(enable.has_value());
  EXPECT_TRUE(enable->enabled);
  EXPECT_EQ(enable->max_edge, 96);

  const auto disable = parse_request(std::string_view {"\x01\x00\x01\x00", 4});
  ASSERT_TRUE(disable.has_value());
  EXPECT_FALSE(disable->enabled);
  EXPECT_EQ(disable->max_edge, 1);
}

TEST(CursorShapeRequest, RefusesWhatTheClientWouldRefuse) {
  EXPECT_FALSE(parse_request(std::string_view {"\x01\x01\x60", 3}).has_value()) << "short";
  EXPECT_FALSE(parse_request(std::string_view {"\x00\x01\x60\x00", 4}).has_value()) << "version 0";
  EXPECT_FALSE(parse_request(std::string_view {"\x01\x02\x60\x00", 4}).has_value()) << "enabled 2";
  EXPECT_FALSE(parse_request(std::string_view {"\x01\x01\x00\x00", 4}).has_value()) << "max edge 0";
  EXPECT_FALSE(parse_request(std::string_view {"\x01\x01\x61\x00", 4}).has_value()) << "max edge 97";
}

TEST(CursorShapeEncoding, HideAndDefaultAreEightBytes) {
  EXPECT_EQ(encode_hide(), (std::vector<std::uint8_t> {1, 0, 0, 0, 0, 0, 0, 0}));
  EXPECT_EQ(encode_default(), (std::vector<std::uint8_t> {1, 1, 0, 0, 0, 0, 0, 0}));
  EXPECT_EQ(encode_show(0x01020304), (std::vector<std::uint8_t> {1, 2, 0, 0, 4, 3, 2, 1}));
  EXPECT_TRUE(encode_show(0).empty()) << "id 0 is reserved";
}

TEST(CursorShapeEncoding, ImageCarriesTheDocumentedFields) {
  image_t image;
  image.width = 2;
  image.height = 3;
  image.hotspot_x = 1;
  image.hotspot_y = 2;
  image.scale = 150;
  image.pixels = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23};

  const auto wire = encode_image(7, image);
  ASSERT_EQ(wire.size(), 20 + 2 * 3 * 4);
  EXPECT_EQ(
    std::vector<std::uint8_t>(wire.begin(), wire.begin() + 8),
    (std::vector<std::uint8_t> {1, 3, 0, 0, 7, 0, 0, 0})
  );
  EXPECT_EQ(
    std::vector<std::uint8_t>(wire.begin() + 8, wire.begin() + 20),
    (std::vector<std::uint8_t> {2, 0, 3, 0, 1, 0, 2, 0, 1, 0, 150, 0})
  );
  EXPECT_TRUE(std::equal(image.pixels.begin(), image.pixels.end(), wire.begin() + 20));
}

TEST(CursorShapeEncoding, RefusesAnImageTheClientWouldRefuse) {
  image_t image;
  image.width = 2;
  image.height = 2;
  image.pixels.assign(16, 0xFF);

  auto broken = image;
  broken.width = 0;
  EXPECT_TRUE(encode_image(1, broken).empty()) << "empty width";
  broken = image;
  broken.height = 97;
  EXPECT_TRUE(encode_image(1, broken).empty()) << "too tall";
  broken = image;
  broken.hotspot_x = 2;
  EXPECT_TRUE(encode_image(1, broken).empty()) << "hotspot outside";
  broken = image;
  broken.scale = 99;
  EXPECT_TRUE(encode_image(1, broken).empty()) << "scale below 100";
  broken = image;
  broken.pixels.pop_back();
  EXPECT_TRUE(encode_image(1, broken).empty()) << "short pixels";
  EXPECT_TRUE(encode_image(0, image).empty()) << "id 0";
}

TEST(CursorShapeImage, ArgbBecomesRgbaWithoutTouchingAlpha) {
  const std::vector<std::uint8_t> argb {0x30, 0x20, 0x10, 0x80};
  EXPECT_EQ(argb_to_rgba(argb), (std::vector<std::uint8_t> {0x10, 0x20, 0x30, 0x80}));
}

TEST(CursorShapeImage, FitKeepsTheShapeAndTheEdge) {
  EXPECT_EQ(fit_within(24, 24, 96), (std::pair<std::uint32_t, std::uint32_t> {24, 24}));
  EXPECT_EQ(fit_within(128, 64, 96), (std::pair<std::uint32_t, std::uint32_t> {96, 48}));
  EXPECT_EQ(fit_within(64, 128, 96), (std::pair<std::uint32_t, std::uint32_t> {48, 96}));
  EXPECT_EQ(fit_within(300, 300, 1), (std::pair<std::uint32_t, std::uint32_t> {1, 1}));
  EXPECT_EQ(fit_within(0, 10, 96), (std::pair<std::uint32_t, std::uint32_t> {0, 0}));
}

TEST(CursorShapeImage, ScalingKeepsTheEdgesOfACursorTheirColour) {
  // A white bar on fully transparent black, halved: the transparent half must not darken it.
  std::vector<std::uint8_t> rgba(8 * 8 * 4, 0);
  for (std::uint32_t y = 0; y < 8; ++y) {
    for (std::uint32_t x = 0; x < 4; ++x) {
      const auto index = (y * 8 + x) * 4;
      rgba[index] = 255;
      rgba[index + 1] = 255;
      rgba[index + 2] = 255;
      rgba[index + 3] = 255;
    }
  }

  const auto scaled = resize_rgba(rgba, 8, 8, 4, 4);
  ASSERT_EQ(scaled.size(), 4 * 4 * 4);
  for (std::size_t i = 0; i < scaled.size(); i += 4) {
    if (scaled[i + 3] > 0) {
      EXPECT_EQ(scaled[i], 255) << "red at " << i / 4;
      EXPECT_EQ(scaled[i + 1], 255) << "green at " << i / 4;
      EXPECT_EQ(scaled[i + 2], 255) << "blue at " << i / 4;
    }
  }
}

TEST(CursorShapeImage, AScaleBelowOneHundredIsNeverSent) {
  EXPECT_EQ(scale_percent(3840, 3840), 100);
  EXPECT_EQ(scale_percent(3840, 1920), 200);
  EXPECT_EQ(scale_percent(3840, 960), 400) << "clamped";
  EXPECT_EQ(scale_percent(0, 1920), 100) << "no capture size yet";
}

TEST(CursorShapeSession, ARequestTurnsTheCursorOffAndSendsTheCurrentShape) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);

  EXPECT_FALSE(session.enabled());
  const auto request = session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});
  ASSERT_TRUE(request.has_value());
  EXPECT_TRUE(session.enabled());
  EXPECT_TRUE(session.host_cursor_hidden());

  // The first answer is the current shape, not a reference to an id the client never saw.
  session.offer(snapshot_of(32, 32));
  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front()[1], 3) << "IMAGE";
  EXPECT_EQ(sent.front().size(), 20 + 32 * 32 * 4);
  EXPECT_EQ(sent.front()[16], 1) << "RGBA8888";

  // The same cursor again is silent.
  session.offer(snapshot_of(32, 32));
  EXPECT_TRUE(collect(session).empty());

  // A client that stops asking gets the cursor back in the video.
  const auto stop = session.apply_request(std::string_view {"\x01\x00\x01\x00", 4});
  ASSERT_TRUE(stop.has_value());
  EXPECT_FALSE(session.enabled());
  EXPECT_FALSE(session.host_cursor_hidden());
}

TEST(CursorShapeSession, ARepeatedImageIsReferencedInsteadOfResent) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});

  session.offer(snapshot_of(16, 16));
  ASSERT_EQ(collect(session).size(), 1U);

  // The arrow goes and comes back: the image is already on the client.
  auto hidden = snapshot_of(16, 16);
  hidden.visible = false;
  session.offer(hidden);
  ASSERT_EQ(collect(session).size(), 1U);
  EXPECT_EQ(collect(session).size(), 0U) << "one hide is enough";

  session.offer(snapshot_of(16, 16));
  const auto back = collect(session);
  ASSERT_EQ(back.size(), 1U);
  EXPECT_EQ(back.front()[1], 2) << "SHOW";
}

TEST(CursorShapeSession, HiddenAndInvisibleCursorsBecomeHide) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});

  auto hidden = snapshot_of(16, 16);
  hidden.visible = false;
  session.offer(hidden);
  auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front(), encode_hide());

  // A cursor Windows hides by handing out an empty image is hidden too.
  session.offer(snapshot_of(16, 16, 0));
  EXPECT_TRUE(collect(session).empty()) << "already hidden";

  session.offer(snapshot_of(16, 16));
  ASSERT_EQ(collect(session).size(), 1U) << "visible again";
}

TEST(CursorShapeSession, ABackendThatCannotHideTheCursorStillHidesTheLocalOne) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  // No display support: the video keeps the host cursor, so the client must not draw a second
  // pointer over it.
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});
  session.offer(snapshot_of(16, 16));

  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front(), encode_hide());
}

TEST(CursorShapeSession, NoPixelsAsksForTheClientsOwnPointer) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});

  auto snapshot = snapshot_of(16, 16);
  snapshot.argb.reset();
  snapshot.serial = 77;
  session.offer(snapshot);

  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front(), encode_default());
}

TEST(CursorShapeSession, AnImageTooLargeForTheClientIsShrunkAndRescaled) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x20\x00", 4});  // max edge 32

  session.offer(snapshot_of(64, 64));
  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  const auto &image = sent.front();
  EXPECT_EQ(image[1], 3) << "IMAGE";
  const auto width = static_cast<std::uint16_t>(image[8] | (image[9] << 8));
  const auto height = static_cast<std::uint16_t>(image[10] | (image[11] << 8));
  const auto scale = static_cast<std::uint16_t>(image[18] | (image[19] << 8));
  EXPECT_EQ(width, 32);
  EXPECT_EQ(height, 32);
  EXPECT_EQ(scale, 100) << "64 to 32 halves the image, and 100 is the floor";
  EXPECT_EQ(image.size(), 20 + 32 * 32 * 4);
}

TEST(CursorShapeSession, AnImageAtTheEdgeKeepsTheScaleThatFitsTheVideo) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(3840, 2160, 1920);  // a 4K desktop streamed at 1080p
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});

  session.offer(snapshot_of(48, 48));
  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  const auto scale = static_cast<std::uint16_t>(sent.front()[18] | (sent.front()[19] << 8));
  EXPECT_EQ(scale, 200) << "the client halves it back to the size the video shows";
}

TEST(CursorShapeSession, AnIdIsReusedOnlyWhileTheClientStillHasIt) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});

  std::vector<std::uint32_t> ids;
  for (std::uint32_t size = 8; size < 8 + cache_entries + 8; ++size) {
    session.offer(snapshot_of(size, size));
    const auto sent = collect(session);
    ASSERT_EQ(sent.size(), 1U) << "size " << size;
    EXPECT_EQ(sent.front()[1], 3) << "a new image every time";
    ids.push_back(id_of(sent.front()));
  }
  EXPECT_EQ(std::find(ids.begin(), ids.end(), 0U), ids.end()) << "ids are non-zero";
  EXPECT_EQ(std::set<std::uint32_t>(ids.begin(), ids.end()).size(), ids.size()) << "ids are unique";
}

TEST(CursorShapeSession, ResyncSendsTheCurrentShapeAgain) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});
  session.offer(snapshot_of(16, 16));
  ASSERT_EQ(collect(session).size(), 1U);

  // The client asked again; the backend offers the same state and it is sent once more.
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});
  session.offer(snapshot_of(16, 16));
  EXPECT_EQ(collect(session).size(), 1U);
}

TEST(CursorShapeSession, ResetEndsTheSessionForTheNextClient) {
  session_t session {std::chrono::milliseconds {0}};
  session.configure(1920, 1080, 1920);
  session.set_display_support(true);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});
  session.offer(snapshot_of(16, 16));
  ASSERT_EQ(collect(session).size(), 1U);

  session.reset();
  EXPECT_FALSE(session.enabled());
  EXPECT_TRUE(collect(session).empty());
}

namespace {
  /// What KWin puts on a managed display's cursor plane: a 512x512 premultiplied buffer with
  /// the image in its top-left corner and everything else transparent.
  snapshot_t kwin_plane(std::uint32_t image_width, std::uint32_t image_height, std::uint8_t alpha = 0xFF) {
    constexpr std::uint32_t edge = 512;
    std::vector<std::uint8_t> argb(std::size_t {edge} * edge * 4, 0);
    for (std::uint32_t y = 0; y < image_height; ++y) {
      for (std::uint32_t x = 0; x < image_width; ++x) {
        const auto index = (std::size_t {y} * edge + x) * 4;
        // White at `alpha`, premultiplied: every colour channel equals alpha.
        argb[index] = alpha;
        argb[index + 1] = alpha;
        argb[index + 2] = alpha;
        argb[index + 3] = alpha;
      }
    }
    snapshot_t snapshot;
    snapshot.visible = true;
    snapshot.x = 100;
    snapshot.y = 50;
    snapshot.image_width = edge;
    snapshot.image_height = edge;
    snapshot.drawn_width = edge;
    snapshot.drawn_height = edge;
    snapshot.argb = std::make_shared<const std::vector<std::uint8_t>>(std::move(argb));
    snapshot.premultiplied = true;
    snapshot.serial = (std::uint64_t {image_width} << 32) | (std::uint64_t {image_height} << 8) | alpha;
    return snapshot;
  }

  /// The plane moved but the bitmap did not: what a backend offers for a pure move.
  snapshot_t moved(const snapshot_t &from, std::int32_t x, std::int32_t y) {
    auto snapshot = from;
    snapshot.argb.reset();
    snapshot.x = x;
    snapshot.y = y;
    return snapshot;
  }

  std::uint16_t u16_at(const std::vector<std::uint8_t> &payload, std::size_t at) {
    return static_cast<std::uint16_t>(payload[at] | (payload[at + 1] << 8));
  }

  /// A session as kmsgrab sets it up on a 1920x1080 output streamed at its own size.
  void start(session_t &session) {
    forget_pointer();
    session.configure(1920, 1080, 1920);
    session.set_display_support(true);
    session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});
  }

  /// Puts the pointer at output pixel (x, y) of the 1920x1080 output.
  void point_at(float x, float y) {
    note_pointer(x / 1920.0f, y / 1080.0f);
  }
}  // namespace

TEST(CursorShapeImage, PremultipliedAlphaIsStraightened) {
  // 50 % white, premultiplied, is (128, 128, 128, 128); straight it is (255, 255, 255, 128).
  const std::vector<std::uint8_t> argb {128, 128, 128, 128, 0, 0, 0, 0};
  EXPECT_EQ(argb_to_rgba(argb, true), (std::vector<std::uint8_t> {255, 255, 255, 128, 0, 0, 0, 0}));
  EXPECT_EQ(argb_to_rgba(argb, false), (std::vector<std::uint8_t> {128, 128, 128, 128, 0, 0, 0, 0}));
}

TEST(CursorShapeImage, AWholePlaneBufferIsCroppedToItsCursor) {
  const auto prepared = prepare(kwin_plane(24, 30));
  EXPECT_EQ(prepared.width, 24U);
  EXPECT_EQ(prepared.height, 30U);
  EXPECT_EQ(prepared.crop_x, 0);
  EXPECT_EQ(prepared.crop_y, 0);
  ASSERT_EQ(prepared.rgba.size(), 24U * 30U * 4U);
  EXPECT_EQ(prepared.rgba[3], 0xFF);

  // The same image is the same content whatever buffer it came in.
  EXPECT_EQ(prepare(kwin_plane(24, 30)).content, prepared.content);
  EXPECT_NE(prepare(kwin_plane(24, 31)).content, prepared.content);

  // A buffer with nothing visible is a hidden cursor.
  EXPECT_TRUE(prepare(kwin_plane(0, 0)).empty());
}

TEST(CursorShapeSession, APlaneBufferArrivesAsItsCursorNotAsASpeck) {
  session_t session {std::chrono::milliseconds {0}};
  start(session);
  point_at(110, 60);
  session.offer(kwin_plane(24, 30));

  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front()[1], 3) << "IMAGE";
  EXPECT_EQ(u16_at(sent.front(), 8), 24) << "width of the cursor, not of the 512 px buffer";
  EXPECT_EQ(u16_at(sent.front(), 10), 30);
  EXPECT_EQ(u16_at(sent.front(), 18), 100) << "nothing was shrunk";
  EXPECT_EQ(u16_at(sent.front(), 12), 10) << "hotspot x: pointer 110 minus plane 100";
  EXPECT_EQ(u16_at(sent.front(), 14), 10) << "hotspot y: pointer 60 minus plane 50";
}

TEST(CursorShapeSession, AMovingPointerDoesNotResendTheImage) {
  session_t session {std::chrono::milliseconds {0}};
  start(session);
  point_at(110, 60);
  const auto plane = kwin_plane(24, 30);
  session.offer(plane);
  ASSERT_EQ(collect(session).size(), 1U);

  // The pointer runs ahead of the plane by a frame: each sample disagrees with the last one.
  for (int step = 1; step <= 20; ++step) {
    point_at(110.0f + step * 12, 60.0f + step * 5);
    session.offer(moved(plane, 100 + (step - 1) * 12, 50 + (step - 1) * 5));
    EXPECT_TRUE(collect(session).empty()) << "step " << step;
  }
}

TEST(CursorShapeSession, TheHotspotSettlesOnceThePointerIsStill) {
  session_t session {std::chrono::milliseconds {0}};
  start(session);

  // The image changed while the pointer was moving: the first sample is 7 px off.
  point_at(117, 60);
  const auto plane = kwin_plane(24, 30);
  session.offer(plane);
  auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(u16_at(sent.front(), 12), 17) << "provisional";

  // The pointer stops at 210; the plane catches up to 200 (hotspot 10).
  point_at(210, 60);
  session.offer(moved(plane, 200, 50));
  EXPECT_TRUE(collect(session).empty()) << "not settled yet";

  std::this_thread::sleep_for(hotspot_settle + std::chrono::milliseconds {10});
  sent = collect(session);
  ASSERT_EQ(sent.size(), 1U) << "the corrected hotspot goes out once";
  EXPECT_EQ(sent.front()[1], 3) << "IMAGE";
  EXPECT_EQ(u16_at(sent.front(), 12), 10);

  // From now on this image keeps its hotspot, wherever the pointer goes.
  point_at(500, 300);
  session.offer(moved(plane, 480, 290));
  EXPECT_TRUE(collect(session).empty());
}

TEST(CursorShapeSession, ALearnedHotspotIsReusedWhenTheImageComesBack) {
  session_t session {std::chrono::milliseconds {0}};
  start(session);
  point_at(110, 60);
  const auto arrow = kwin_plane(24, 30);
  session.offer(arrow);
  ASSERT_EQ(collect(session).size(), 1U);
  std::this_thread::sleep_for(hotspot_settle + std::chrono::milliseconds {10});
  EXPECT_TRUE(collect(session).empty()) << "the sample was already right";

  // Over a text field the image changes, and back again: the arrow is a reference.
  point_at(304, 104);
  session.offer(kwin_plane(9, 20));
  ASSERT_EQ(collect(session).size(), 1U);
  point_at(410, 160);
  auto back = arrow;
  back.x = 400;
  back.y = 150;
  session.offer(back);
  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front()[1], 2) << "SHOW: same image, same hotspot";
}

TEST(CursorShapeSession, AnOutputWithoutACursorPlaneKeepsTheCursorInTheVideo) {
  session_t session {std::chrono::milliseconds {0}};
  forget_pointer();
  session.configure(1920, 1080, 1920);
  session.set_display_support(false);
  session.apply_request(std::string_view {"\x01\x01\x60\x00", 4});

  EXPECT_FALSE(session.host_cursor_hidden()) << "nothing to hand over, so nothing is taken out";
  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front(), encode_hide()) << "the client shows the cursor that is in the video";

  // A plane appears (KWin switched to a hardware cursor): the session follows.
  session.set_display_support(true);
  EXPECT_TRUE(session.host_cursor_hidden());
  point_at(110, 60);
  session.offer(kwin_plane(24, 30));
  const auto image = collect(session);
  ASSERT_EQ(image.size(), 1U);
  EXPECT_EQ(image.front()[1], 3);
}

TEST(CursorShapeSession, APureMoveKeepsTheImage) {
  session_t session {std::chrono::milliseconds {0}};
  start(session);
  point_at(110, 60);
  const auto plane = kwin_plane(24, 30);
  session.offer(plane);
  ASSERT_EQ(collect(session).size(), 1U);

  session.offer(moved(plane, 300, 300));
  EXPECT_TRUE(collect(session).empty()) << "no bitmap, same serial: nothing new to draw";

  // A new serial without a bitmap is a cursor the backend could not read.
  auto unreadable = moved(plane, 300, 300);
  unreadable.serial += 1;
  session.offer(unreadable);
  const auto sent = collect(session);
  ASSERT_EQ(sent.size(), 1U);
  EXPECT_EQ(sent.front(), encode_default());
}
