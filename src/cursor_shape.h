/**
 * @file src/cursor_shape.h
 * @brief Host side of the client-drawn cursor extension (control messages 0x5540 and 0x5541).
 *
 * A client that sends absolute positions (desktop-pointer mouse mode, "local cursor" on a touch
 * device) can draw the pointer itself, with no round trip to the host. Without help from the
 * host it does not know what the cursor looks like: a desktop client then hides its own pointer
 * and shows the host's cursor in the video, a full round trip behind the hand, and a touch
 * client draws a plain arrow while the host's cursor may still show in the video.
 *
 * This extension lets the host send its cursor image, its hotspot and whether it is visible,
 * and leave the cursor out of the captured frames while the client draws it. The client keeps
 * sending absolute positions; there is no position message in either direction.
 *
 * Wire format, version 1 (little-endian, reliable, on the encrypted control stream):
 *
 *   request, client to host (4 bytes): version u8, enabled u8, max edge u16
 *   shape, host to client: header (8 bytes) then, for an image, 12 more and the pixels:
 *     version u8, kind u8 (0 hide, 1 default, 2 show, 3 image), reserved u16, id u32
 *     width u16, height u16, hotspot x u16, hotspot y u16, format u8 (1 = RGBA8888),
 *     reserved u8, scale u16, then width * height RGBA pixels, rows top to bottom.
 *
 * Both sides keep the 32 most recently used ids, so a repeated image is sent once and then
 * referenced. The host sends the current shape as soon as it is asked, and again whenever the
 * image, the hotspot or the visibility changes.
 *
 * This file carries no platform code: the capture backends hand over a snapshot as the
 * platform stores it (ARGB8888, the layout a DRM cursor plane and the Windows shaders use) and
 * this translation unit turns it into the wire format.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cursor_shape {
  /// Control message type of a shape request (client to host).
  inline constexpr std::uint16_t request_message_type = 0x5540;
  /// Control message type of a shape (host to client).
  inline constexpr std::uint16_t shape_message_type = 0x5541;
  /// The document version this host speaks.
  inline constexpr std::uint8_t protocol_version = 1;
  /// Largest width or height an image may have.
  inline constexpr std::uint16_t max_edge_limit = 96;
  /// Ids each side keeps: an image is sent once and then referenced by id.
  inline constexpr std::size_t cache_entries = 32;
  /// Display scales an image may carry, in percent.
  inline constexpr std::uint16_t min_scale = 100;
  inline constexpr std::uint16_t max_scale = 400;
  /// Encoded sizes.
  inline constexpr std::size_t request_bytes = 4;
  inline constexpr std::size_t header_bytes = 8;
  inline constexpr std::size_t image_header_bytes = 12;
  /// The largest message either side may send.
  inline constexpr std::size_t max_payload_bytes =
    header_bytes + image_header_bytes + std::size_t {max_edge_limit} * max_edge_limit * 4;

  /// The value a host puts in serverinfo so a client knows it speaks this extension.
  inline constexpr char serverinfo_field[] = "CursorShapeVersion";

  /// A validated request.
  struct request_t {
    bool enabled {false};
    std::uint16_t max_edge {0};
  };

  /// Parses a request; a version of 0, an `enabled` other than 0 or 1 and a max edge outside
  /// 1-96 reject it, as the client's own parser does.
  std::optional<request_t> parse_request(std::string_view payload);

  /// One cursor image as the client takes it.
  struct image_t {
    std::uint16_t width {};
    std::uint16_t height {};
    std::uint16_t hotspot_x {};
    std::uint16_t hotspot_y {};
    std::uint16_t scale {min_scale};
    /// `width * height` RGBA8888 pixels, rows top to bottom.
    std::vector<std::uint8_t> pixels;

    bool valid() const;
  };

  /// Encoders. `encode_image` returns an empty vector for an invalid image or id 0.
  std::vector<std::uint8_t> encode_hide();
  std::vector<std::uint8_t> encode_default();
  std::vector<std::uint8_t> encode_show(std::uint32_t id);
  std::vector<std::uint8_t> encode_image(std::uint32_t id, const image_t &image);

  /**
   * @brief One cursor state as a capture backend sees it.
   *
   * `x` and `y` are where the compositor put the top-left of the cursor buffer, in captured-surface
   * pixels; they may be negative near the top or left edge. The bitmap is shared, not copied, and
   * only travels when it changed: a backend that only saw the cursor move leaves `argb` empty
   * and keeps `serial`.
   */
  struct snapshot_t {
    bool visible {};
    std::int32_t x {};
    std::int32_t y {};
    /// Size of the bitmap.
    std::uint32_t image_width {};
    std::uint32_t image_height {};
    /// Size it is drawn at; differs from the bitmap size when the display scales the cursor.
    std::uint32_t drawn_width {};
    std::uint32_t drawn_height {};
    /// `image_width * image_height * 4` bytes, ARGB8888 (bytes B, G, R, A), rows top to bottom.
    std::shared_ptr<const std::vector<std::uint8_t>> argb;
    /// KMS cursor planes and the Windows shaders hold premultiplied alpha; the protocol does not.
    bool premultiplied {true};
    /// Changes whenever the backend saw a different bitmap.
    std::uint64_t serial {};
    /// The hotspot in bitmap pixels, when the platform knows it. A DRM cursor plane does not.
    std::optional<std::pair<std::int32_t, std::int32_t>> hotspot;
  };

  /**
   * @brief A cursor bitmap reduced to what the client draws.
   *
   * A compositor may hand the plane a buffer much larger than the cursor (the plane's full
   * size, up to 512 by 512) with the image in one corner, so the bitmap is cropped to its
   * visible pixels and its alpha straightened once, when it changes.
   */
  struct prepared_t {
    /// Hash of the cropped pixels and their size: the identity of a cursor image.
    std::uint64_t content {};
    /// Where the crop starts in the bitmap.
    std::int32_t crop_x {};
    std::int32_t crop_y {};
    std::uint32_t width {};
    std::uint32_t height {};
    /// Drawn size over bitmap size, per axis.
    float draw_x {1.0f};
    float draw_y {1.0f};
    /// `width * height` RGBA8888 pixels, straight alpha. Empty when nothing is visible.
    std::vector<std::uint8_t> rgba;

    bool empty() const {
      return rgba.empty();
    }
  };

  /// Crops `argb` to its visible pixels and converts it to straight-alpha RGBA.
  prepared_t prepare(const snapshot_t &snapshot);

  /// ARGB8888 to the RGBA8888 the protocol carries; straightens premultiplied alpha.
  std::vector<std::uint8_t> argb_to_rgba(const std::vector<std::uint8_t> &argb, bool premultiplied = false);

  /// `rgba` resampled to `width` by `height`, alpha-premultiplied while filtering so the
  /// transparent black around a cursor does not darken its edges.
  std::vector<std::uint8_t> resize_rgba(
    const std::vector<std::uint8_t> &rgba,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t target_width,
    std::uint32_t target_height
  );

  /// The size a bitmap is brought to so neither edge exceeds `max_edge`, keeping its shape.
  std::pair<std::uint32_t, std::uint32_t> fit_within(
    std::uint32_t width,
    std::uint32_t height,
    std::uint16_t max_edge
  );

  /// The scale an image carries so the client draws it at the size the video shows it.
  std::uint16_t scale_percent(std::uint32_t capture_width, std::uint32_t video_width);

  /**
   * @brief The last absolute position the client asked for, as a fraction of the captured output.
   *
   * A DRM cursor plane carries no hotspot: the compositor puts the plane at pointer minus hotspot.
   * The session learns the hotspot of each image from this position and the plane's, once the
   * pointer has been still long enough for the plane to have caught up.
   */
  void note_pointer(float x, float y);

  /// Relative motion moves the pointer somewhere this host cannot see; forget the position.
  void forget_pointer();

  struct pointer_t {
    bool valid {false};
    float x {};
    float y {};
    /// When the position last changed.
    std::chrono::steady_clock::time_point changed_at {};
  };

  pointer_t pointer();

  /// How long the pointer must be still before a hotspot sampled from it is trusted.
  inline constexpr auto hotspot_settle = std::chrono::milliseconds {50};

  /**
   * @brief What a capture backend calls, from its capture thread.
   */
  class sink_t {
  public:
    virtual ~sink_t() = default;
    /// Sizes the scale field: images are sent at captured-surface size, and a video smaller
    /// than the capture shows them proportionally smaller.
    virtual void configure(std::uint32_t capture_width, std::uint32_t capture_height, std::uint32_t video_width) = 0;
    /// Whether the backend can hand the cursor over and leave it out of the frames right now: a
    /// KMS output without a cursor plane cannot, because the compositor draws it into the frame.
    virtual void set_display_support(bool supported) = 0;
    /// A new cursor state.
    virtual void offer(const snapshot_t &snapshot) = 0;
    /// Whether the cursor must stay out of the captured frames.
    virtual bool host_cursor_hidden() const = 0;
    /// Whether the backend should offer the full current state again, bitmap included, for
    /// example right after a client asked for shapes and the cursor has been still since.
    virtual bool resync_requested() = 0;
  };

  /**
   * @brief One stream's shape session.
   *
   * `apply_request` and `drain` run on the control thread; `configure`, `set_display_support`,
   * `offer`, `host_cursor_hidden` and `resync_requested` on the capture thread.
   */
  class session_t final: public sink_t {
  public:
    /// `image_interval` spaces images out so an animated cursor cannot turn the control stream
    /// into a video stream; hide and default go at once, and a reference costs nothing.
    explicit session_t(std::chrono::milliseconds image_interval = std::chrono::milliseconds {16}):
        image_interval_ {image_interval} {
    }

    void configure(std::uint32_t capture_width, std::uint32_t capture_height, std::uint32_t video_width) override;
    void set_display_support(bool supported) override;

    /// Applies a 0x5540 request. Returns the parsed request, or nothing when it is malformed.
    std::optional<request_t> apply_request(std::string_view payload);

    bool enabled() const {
      return enabled_.load(std::memory_order_acquire);
    }

    void offer(const snapshot_t &snapshot) override;
    bool host_cursor_hidden() const override;
    bool resync_requested() override;

    /// Sends what the client needs to match the host cursor, if anything changed and the throttle
    /// allows. Returns true when it sent something. `send` runs without the session's lock held.
    bool drain(const std::function<void(const std::string_view &)> &send);

    /// Ends the session at stream end: the next client starts from its own state.
    void reset();

  private:
    struct hotspot_t {
      std::int32_t x {};
      std::int32_t y {};
      bool stable {false};
    };

    hotspot_t hotspot_for(const prepared_t &image, const pointer_t &pointer, std::chrono::steady_clock::time_point now);
    std::uint32_t id_for(std::uint64_t key);
    bool cached(std::uint64_t key) const;
    void forget_cache();

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_ {false};
    std::atomic<bool> resync_ {false};
    std::atomic<bool> display_support_ {false};
    std::uint16_t max_edge_ {max_edge_limit};
    std::uint16_t scale_ {min_scale};
    std::uint32_t capture_width_ {};
    std::uint32_t capture_height_ {};

    // The latest state the backend offered.
    bool have_position_ {false};
    bool visible_ {false};
    std::int32_t x_ {};
    std::int32_t y_ {};
    std::uint64_t serial_ {};
    std::shared_ptr<const prepared_t> image_;
    std::optional<std::pair<std::int32_t, std::int32_t>> platform_hotspot_;

    // One hotspot per cursor image, in cropped-image pixels: provisional until the pointer has
    // been still, then fixed, so a moving pointer cannot resend the same image over and over.
    std::unordered_map<std::uint64_t, hotspot_t> hotspots_;

    // What the client has.
    std::uint64_t sent_key_ {};
    bool sent_anything_ {false};
    std::chrono::steady_clock::time_point next_send_ {};
    std::deque<std::pair<std::uint32_t, std::uint64_t>> cache_;
    std::uint32_t next_id_ {1};
    std::chrono::milliseconds image_interval_;
  };

  /**
   * @brief The session that draws the cursor on its client, for the capture backend to adopt.
   *
   * A backend that can leave the cursor out of the video asks for it once per frame; the shared
   * pointer covers a stream that ends between two frames. Only one session draws the cursor at
   * a time, so the most recent client that asked for shapes owns it.
   */
  void attach(const std::shared_ptr<sink_t> &sink);
  void detach(const sink_t *sink);
  std::shared_ptr<sink_t> active();
}  // namespace cursor_shape
