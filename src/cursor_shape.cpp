/**
 * @file src/cursor_shape.cpp
 * @brief Host side of the client-drawn cursor extension.
 */
#include "cursor_shape.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

using namespace std::literals;

namespace cursor_shape {
  namespace {
    std::mutex sink_mutex;
    std::shared_ptr<sink_t> sink_holder;

    std::mutex pointer_mutex;
    pointer_t pointer_state;

    constexpr std::uint64_t fnv_offset = 0xcbf29ce484222325ULL;
    constexpr std::uint64_t fnv_prime = 0x100000001b3ULL;

    void hash_bytes(std::uint64_t &hash, const void *data, std::size_t size) {
      const auto *bytes = static_cast<const std::uint8_t *>(data);
      for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= fnv_prime;
      }
    }

    template<typename T>
    void hash_value(std::uint64_t &hash, T value) {
      hash_bytes(hash, &value, sizeof(value));
    }

    std::uint8_t clamp_byte(float value) {
      return static_cast<std::uint8_t>(std::clamp(value, 0.0f, 255.0f) + 0.5f);
    }
  }  // namespace

  std::optional<request_t> parse_request(std::string_view payload) {
    if (payload.size() < request_bytes) {
      return std::nullopt;
    }
    const auto version = static_cast<std::uint8_t>(payload[0]);
    const auto enabled = static_cast<std::uint8_t>(payload[1]);
    const auto max_edge = static_cast<std::uint16_t>(
      static_cast<std::uint8_t>(payload[2]) | (static_cast<std::uint16_t>(static_cast<std::uint8_t>(payload[3])) << 8)
    );
    if (version == 0 || enabled > 1 || max_edge < 1 || max_edge > max_edge_limit) {
      return std::nullopt;
    }
    return request_t {enabled == 1, max_edge};
  }

  bool image_t::valid() const {
    return width >= 1 && width <= max_edge_limit && height >= 1 && height <= max_edge_limit &&
           hotspot_x < width && hotspot_y < height && scale >= min_scale && scale <= max_scale &&
           pixels.size() == std::size_t {width} * height * 4;
  }

  namespace {
    std::vector<std::uint8_t> encode_header(std::uint8_t kind, std::uint32_t id) {
      std::vector<std::uint8_t> out(header_bytes, 0);
      out[0] = protocol_version;
      out[1] = kind;
      // bytes 2 and 3 are reserved
      out[4] = static_cast<std::uint8_t>(id & 0xFF);
      out[5] = static_cast<std::uint8_t>((id >> 8) & 0xFF);
      out[6] = static_cast<std::uint8_t>((id >> 16) & 0xFF);
      out[7] = static_cast<std::uint8_t>((id >> 24) & 0xFF);
      return out;
    }

    void append_u16(std::vector<std::uint8_t> &out, std::uint16_t value) {
      out.push_back(static_cast<std::uint8_t>(value & 0xFF));
      out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
    }
  }  // namespace

  std::vector<std::uint8_t> encode_hide() {
    return encode_header(0, 0);
  }

  std::vector<std::uint8_t> encode_default() {
    return encode_header(1, 0);
  }

  std::vector<std::uint8_t> encode_show(std::uint32_t id) {
    if (id == 0) {
      return {};
    }
    return encode_header(2, id);
  }

  std::vector<std::uint8_t> encode_image(std::uint32_t id, const image_t &image) {
    if (id == 0 || !image.valid()) {
      return {};
    }
    auto out = encode_header(3, id);
    out.reserve(header_bytes + image_header_bytes + image.pixels.size());
    append_u16(out, image.width);
    append_u16(out, image.height);
    append_u16(out, image.hotspot_x);
    append_u16(out, image.hotspot_y);
    out.push_back(1);  // format: RGBA8888
    out.push_back(0);  // reserved
    append_u16(out, image.scale);
    out.insert(out.end(), image.pixels.begin(), image.pixels.end());
    return out;
  }

  std::vector<std::uint8_t> argb_to_rgba(const std::vector<std::uint8_t> &argb, bool premultiplied) {
    std::vector<std::uint8_t> rgba(argb.size(), 0);
    for (std::size_t i = 0; i + 3 < argb.size(); i += 4) {
      const std::uint32_t alpha = argb[i + 3];
      std::uint32_t red = argb[i + 2];
      std::uint32_t green = argb[i + 1];
      std::uint32_t blue = argb[i];
      if (premultiplied) {
        if (alpha == 0) {
          red = green = blue = 0;
        } else if (alpha != 255) {
          red = std::min<std::uint32_t>(255, (red * 255 + alpha / 2) / alpha);
          green = std::min<std::uint32_t>(255, (green * 255 + alpha / 2) / alpha);
          blue = std::min<std::uint32_t>(255, (blue * 255 + alpha / 2) / alpha);
        }
      }
      rgba[i] = static_cast<std::uint8_t>(red);
      rgba[i + 1] = static_cast<std::uint8_t>(green);
      rgba[i + 2] = static_cast<std::uint8_t>(blue);
      rgba[i + 3] = static_cast<std::uint8_t>(alpha);
    }
    return rgba;
  }

  prepared_t prepare(const snapshot_t &snapshot) {
    prepared_t prepared;
    const auto width = snapshot.image_width;
    const auto height = snapshot.image_height;
    if (!snapshot.argb || width == 0 || height == 0 || snapshot.argb->size() != std::size_t {width} * height * 4) {
      return prepared;
    }
    const auto &argb = *snapshot.argb;

    // The visible box: everything outside it is transparent padding of the plane's buffer.
    std::uint32_t min_x = width;
    std::uint32_t min_y = height;
    std::uint32_t max_x = 0;
    std::uint32_t max_y = 0;
    for (std::uint32_t y = 0; y < height; ++y) {
      const auto *row = argb.data() + std::size_t {y} * width * 4;
      for (std::uint32_t x = 0; x < width; ++x) {
        if (row[x * 4 + 3] != 0) {
          min_x = std::min(min_x, x);
          max_x = std::max(max_x, x);
          min_y = std::min(min_y, y);
          max_y = std::max(max_y, y);
        }
      }
    }
    if (min_x > max_x || min_y > max_y) {
      return prepared;  // nothing visible: a hidden cursor
    }

    prepared.crop_x = static_cast<std::int32_t>(min_x);
    prepared.crop_y = static_cast<std::int32_t>(min_y);
    prepared.width = max_x - min_x + 1;
    prepared.height = max_y - min_y + 1;
    prepared.draw_x = snapshot.drawn_width ? static_cast<float>(snapshot.drawn_width) / width : 1.0f;
    prepared.draw_y = snapshot.drawn_height ? static_cast<float>(snapshot.drawn_height) / height : 1.0f;

    std::vector<std::uint8_t> cropped(std::size_t {prepared.width} * prepared.height * 4);
    for (std::uint32_t y = 0; y < prepared.height; ++y) {
      std::memcpy(
        cropped.data() + std::size_t {y} * prepared.width * 4,
        argb.data() + (std::size_t {y + min_y} * width + min_x) * 4,
        std::size_t {prepared.width} * 4
      );
    }
    prepared.rgba = argb_to_rgba(cropped, snapshot.premultiplied);

    std::uint64_t hash = fnv_offset;
    hash_value(hash, prepared.width);
    hash_value(hash, prepared.height);
    hash_value(hash, prepared.draw_x);
    hash_value(hash, prepared.draw_y);
    hash_bytes(hash, prepared.rgba.data(), prepared.rgba.size());
    prepared.content = hash ? hash : 1;
    return prepared;
  }

  std::vector<std::uint8_t> resize_rgba(
    const std::vector<std::uint8_t> &rgba,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t target_width,
    std::uint32_t target_height
  ) {
    if (width == 0 || height == 0 || target_width == 0 || target_height == 0) {
      return {};
    }
    if (rgba.size() != std::size_t {width} * height * 4) {
      return {};
    }
    if (width == target_width && height == target_height) {
      return rgba;
    }

    std::vector<std::uint8_t> out(std::size_t {target_width} * target_height * 4, 0);
    const auto scale_x = static_cast<float>(width) / target_width;
    const auto scale_y = static_cast<float>(height) / target_height;
    for (std::uint32_t y = 0; y < target_height; ++y) {
      const auto source_y = (y + 0.5f) * scale_y - 0.5f;
      const auto y0 = static_cast<std::uint32_t>(std::clamp(source_y, 0.0f, static_cast<float>(height - 1)));
      const auto y1 = std::min(y0 + 1, height - 1);
      const auto fy = std::clamp(source_y - static_cast<float>(y0), 0.0f, 1.0f);
      for (std::uint32_t x = 0; x < target_width; ++x) {
        const auto source_x = (x + 0.5f) * scale_x - 0.5f;
        const auto x0 = static_cast<std::uint32_t>(std::clamp(source_x, 0.0f, static_cast<float>(width - 1)));
        const auto x1 = std::min(x0 + 1, width - 1);
        const auto fx = std::clamp(source_x - static_cast<float>(x0), 0.0f, 1.0f);

        float accum[4] {0.0f, 0.0f, 0.0f, 0.0f};
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 4> corners {
          std::pair {x0, y0},
          std::pair {x1, y0},
          std::pair {x0, y1},
          std::pair {x1, y1}
        };
        const std::array<float, 4> weights {
          (1.0f - fx) * (1.0f - fy),
          fx * (1.0f - fy),
          (1.0f - fx) * fy,
          fx * fy
        };
        for (std::size_t corner = 0; corner < corners.size(); ++corner) {
          const auto index = (std::size_t {corners[corner].second} * width + corners[corner].first) * 4;
          const auto alpha = static_cast<float>(rgba[index + 3]) / 255.0f;
          for (std::size_t channel = 0; channel < 3; ++channel) {
            // Premultiplied while filtering: the colour of a fully transparent pixel (black) must
            // not bleed into the edges and darken them.
            accum[channel] += static_cast<float>(rgba[index + channel]) * alpha * weights[corner];
          }
          accum[3] += static_cast<float>(rgba[index + 3]) * weights[corner];
        }

        const auto out_alpha = std::clamp(accum[3], 0.0f, 255.0f);
        const auto out_index = (std::size_t {y} * target_width + x) * 4;
        if (out_alpha <= 0.0f) {
          continue;
        }
        const auto unpremultiply = 255.0f / out_alpha;
        for (std::size_t channel = 0; channel < 3; ++channel) {
          out[out_index + channel] = clamp_byte(accum[channel] * unpremultiply);
        }
        out[out_index + 3] = clamp_byte(out_alpha);
      }
    }
    return out;
  }

  std::pair<std::uint32_t, std::uint32_t> fit_within(
    std::uint32_t width,
    std::uint32_t height,
    std::uint16_t max_edge
  ) {
    if (width == 0 || height == 0) {
      return {0, 0};
    }
    if (width <= max_edge && height <= max_edge) {
      return {width, height};
    }
    const auto factor = std::min(
      static_cast<float>(max_edge) / width,
      static_cast<float>(max_edge) / height
    );
    const auto target_width = static_cast<std::uint32_t>(std::max(1.0f, std::round(width * factor)));
    const auto target_height = static_cast<std::uint32_t>(std::max(1.0f, std::round(height * factor)));
    return {
      std::min<std::uint32_t>(target_width, max_edge),
      std::min<std::uint32_t>(target_height, max_edge)
    };
  }

  std::uint16_t scale_percent(std::uint32_t capture_width, std::uint32_t video_width) {
    if (capture_width == 0 || video_width == 0 || video_width >= capture_width) {
      return min_scale;
    }
    const auto percent = static_cast<std::uint32_t>(
      (static_cast<std::uint64_t>(capture_width) * 100 + video_width / 2) / video_width
    );
    return static_cast<std::uint16_t>(std::clamp<std::uint32_t>(percent, min_scale, max_scale));
  }

  void note_pointer(float x, float y) {
    x = std::clamp(x, 0.0f, 1.0f);
    y = std::clamp(y, 0.0f, 1.0f);
    std::lock_guard lock {pointer_mutex};
    if (!pointer_state.valid || pointer_state.x != x || pointer_state.y != y) {
      pointer_state.valid = true;
      pointer_state.x = x;
      pointer_state.y = y;
      pointer_state.changed_at = std::chrono::steady_clock::now();
    }
  }

  void forget_pointer() {
    std::lock_guard lock {pointer_mutex};
    pointer_state.valid = false;
  }

  pointer_t pointer() {
    std::lock_guard lock {pointer_mutex};
    return pointer_state;
  }

  void session_t::configure(std::uint32_t capture_width, std::uint32_t capture_height, std::uint32_t video_width) {
    std::lock_guard lock {mutex_};
    capture_width_ = capture_width;
    capture_height_ = capture_height;
    scale_ = scale_percent(capture_width, video_width);
  }

  void session_t::set_display_support(bool supported) {
    display_support_.store(supported, std::memory_order_release);
  }

  std::optional<request_t> session_t::apply_request(std::string_view payload) {
    const auto request = parse_request(payload);
    if (!request) {
      return std::nullopt;
    }

    std::lock_guard lock {mutex_};
    // Every enable is a fresh session on both sides: the client emptied its cache, so this side
    // forgets what it sent and the backend hands over the full state again.
    forget_cache();
    sent_anything_ = false;
    sent_key_ = 0;
    next_send_ = {};
    if (request->enabled) {
      max_edge_ = request->max_edge;
      enabled_.store(true, std::memory_order_release);
      resync_.store(true, std::memory_order_release);
    } else {
      enabled_.store(false, std::memory_order_release);
      resync_.store(false, std::memory_order_release);
    }
    return request;
  }

  void session_t::offer(const snapshot_t &snapshot) {
    if (!enabled_.load(std::memory_order_acquire)) {
      return;
    }

    // The bitmap work happens once per new image and outside the lock.
    std::shared_ptr<const prepared_t> prepared;
    if (snapshot.argb) {
      prepared = std::make_shared<const prepared_t>(prepare(snapshot));
    }

    std::lock_guard lock {mutex_};
    have_position_ = true;
    visible_ = snapshot.visible;
    x_ = snapshot.x;
    y_ = snapshot.y;
    if (prepared) {
      image_ = std::move(prepared);
      serial_ = snapshot.serial;
      platform_hotspot_ = snapshot.hotspot;
    } else if (snapshot.serial != serial_) {
      // A different bitmap the backend did not hand over: draw the client's own pointer.
      image_.reset();
      serial_ = snapshot.serial;
      platform_hotspot_.reset();
    }
  }

  bool session_t::host_cursor_hidden() const {
    return enabled_.load(std::memory_order_acquire) && display_support_.load(std::memory_order_acquire);
  }

  bool session_t::resync_requested() {
    return enabled_.load(std::memory_order_acquire) && resync_.exchange(false, std::memory_order_acq_rel);
  }

  void session_t::forget_cache() {
    cache_.clear();
    next_id_ = 1;
  }

  bool session_t::cached(std::uint64_t key) const {
    return std::any_of(cache_.begin(), cache_.end(), [key](const auto &entry) {
      return entry.second == key;
    });
  }

  std::uint32_t session_t::id_for(std::uint64_t key) {
    for (auto it = cache_.begin(); it != cache_.end(); ++it) {
      if (it->second == key) {
        const auto id = it->first;
        cache_.erase(it);
        cache_.emplace_back(id, key);
        return id;
      }
    }

    const auto id = next_id_++;
    if (next_id_ == 0) {
      next_id_ = 1;
    }
    cache_.emplace_back(id, key);
    while (cache_.size() > cache_entries) {
      cache_.pop_front();
    }
    return id;
  }

  session_t::hotspot_t session_t::hotspot_for(
    const prepared_t &image,
    const pointer_t &pointer,
    std::chrono::steady_clock::time_point now
  ) {
    if (platform_hotspot_) {
      return {platform_hotspot_->first - image.crop_x, platform_hotspot_->second - image.crop_y, true};
    }

    auto known = hotspots_.find(image.content);
    if (known != hotspots_.end() && known->second.stable) {
      return known->second;
    }

    if (known == hotspots_.end() && hotspots_.size() >= 128) {
      hotspots_.clear();  // a theme has a few dozen cursors; this only bounds a pathological one
    }

    if (pointer.valid && capture_width_ && capture_height_) {
      // The compositor puts the plane at pointer minus hotspot, so their distance is the hotspot.
      // While the pointer moves the plane lags it by a frame or so: the first sample is kept as
      // a provisional value, and once the pointer has been still the hotspot of this image is
      // final. Each image is therefore sent at most twice, however much the pointer moves.
      const auto pointer_x = std::min(pointer.x * capture_width_, static_cast<float>(capture_width_ - 1));
      const auto pointer_y = std::min(pointer.y * capture_height_, static_cast<float>(capture_height_ - 1));
      const hotspot_t sample {
        static_cast<std::int32_t>(std::lround((pointer_x - x_) / image.draw_x)) - image.crop_x,
        static_cast<std::int32_t>(std::lround((pointer_y - y_) / image.draw_y)) - image.crop_y,
        now - pointer.changed_at >= hotspot_settle,
      };
      if (known == hotspots_.end() || sample.stable) {
        hotspots_[image.content] = sample;
      }
    } else if (known == hotspots_.end()) {
      // No position to learn from yet: the buffer's corner, which is where an arrow points.
      hotspots_[image.content] = {-image.crop_x, -image.crop_y, false};
    }
    return hotspots_[image.content];
  }

  bool session_t::drain(const std::function<void(const std::string_view &)> &send) {
    std::vector<std::uint8_t> payload;
    {
      std::lock_guard lock {mutex_};
      if (!enabled_.load(std::memory_order_acquire)) {
        return false;
      }
      const auto now = std::chrono::steady_clock::now();

      constexpr std::uint64_t hide_key = 1;
      constexpr std::uint64_t default_key = 2;

      std::uint64_t key = 0;
      std::shared_ptr<const prepared_t> image;
      hotspot_t hotspot;
      if (!display_support_.load(std::memory_order_acquire)) {
        // The compositor draws the cursor into the frame: the client must show that one.
        key = hide_key;
      } else if (!have_position_) {
        return false;
      } else if (!visible_) {
        key = hide_key;
      } else if (!image_) {
        key = default_key;
      } else if (image_->empty()) {
        key = hide_key;  // a fully transparent cursor is a hidden one
      } else {
        image = image_;
        hotspot = hotspot_for(*image, cursor_shape::pointer(), now);
        hotspot.x = std::clamp<std::int32_t>(hotspot.x, 0, static_cast<std::int32_t>(image->width) - 1);
        hotspot.y = std::clamp<std::int32_t>(hotspot.y, 0, static_cast<std::int32_t>(image->height) - 1);
        std::uint64_t hash = fnv_offset;
        hash_value(hash, image->content);
        hash_value(hash, hotspot.x);
        hash_value(hash, hotspot.y);
        hash_value(hash, scale_);
        hash_value(hash, max_edge_);
        key = hash > default_key ? hash : hash + default_key + 1;
      }

      if (sent_anything_ && key == sent_key_) {
        return false;
      }

      if (key == hide_key) {
        payload = encode_hide();
      } else if (key == default_key) {
        payload = encode_default();
      } else if (cached(key)) {
        payload = encode_show(id_for(key));  // the client still has it: eight bytes
      } else {
        if (now < next_send_) {
          return false;
        }

        // The image the client draws: the visible box at its drawn size, fitted into the
        // client's largest edge, with the hotspot and the scale following both resizes.
        const auto drawn = [](std::uint32_t size, float ratio) {
          return std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(size * ratio)));
        };
        const auto drawn_width = drawn(image->width, image->draw_x);
        const auto drawn_height = drawn(image->height, image->draw_y);
        const auto [width, height] = fit_within(drawn_width, drawn_height, max_edge_);
        image_t message;
        message.width = static_cast<std::uint16_t>(width);
        message.height = static_cast<std::uint16_t>(height);
        message.pixels = width == image->width && height == image->height ?
                           image->rgba :
                           resize_rgba(image->rgba, image->width, image->height, width, height);
        const auto ratio_x = static_cast<float>(width) / image->width;
        const auto ratio_y = static_cast<float>(height) / image->height;
        const auto scaled_hotspot = [](std::int32_t value, float ratio, std::uint32_t size) {
          const auto scaled = static_cast<std::int32_t>(std::lround(value * ratio));
          return static_cast<std::uint16_t>(std::clamp<std::int32_t>(scaled, 0, static_cast<std::int32_t>(size) - 1));
        };
        message.hotspot_x = scaled_hotspot(hotspot.x, ratio_x, width);
        message.hotspot_y = scaled_hotspot(hotspot.y, ratio_y, height);
        // The client draws `width * 100 / scale` pixels; it must cover what the video shows.
        const auto shrink = static_cast<float>(width) / drawn_width;
        const auto scale = std::clamp<long>(std::lround(scale_ * shrink), min_scale, max_scale);
        message.scale = static_cast<std::uint16_t>(scale);

        payload = encode_image(id_for(key), message);
        if (payload.empty()) {
          payload = encode_default();
          key = default_key;
        } else {
          next_send_ = now + image_interval_;
        }
      }

      sent_key_ = key;
      sent_anything_ = true;
    }

    send(std::string_view {reinterpret_cast<const char *>(payload.data()), payload.size()});
    return true;
  }

  void attach(const std::shared_ptr<sink_t> &sink) {
    std::lock_guard lock {sink_mutex};
    sink_holder = sink;
  }

  void detach(const sink_t *sink) {
    std::lock_guard lock {sink_mutex};
    if (sink_holder.get() == sink) {
      sink_holder.reset();
    }
  }

  std::shared_ptr<sink_t> active() {
    std::lock_guard lock {sink_mutex};
    return sink_holder;
  }

  void session_t::reset() {
    std::lock_guard lock {mutex_};
    enabled_.store(false, std::memory_order_release);
    resync_.store(false, std::memory_order_release);
    display_support_.store(false, std::memory_order_release);
    have_position_ = false;
    visible_ = false;
    image_.reset();
    platform_hotspot_.reset();
    serial_ = 0;
    hotspots_.clear();
    forget_cache();
    sent_anything_ = false;
    sent_key_ = 0;
    next_send_ = {};
    max_edge_ = max_edge_limit;
    scale_ = min_scale;
  }
}  // namespace cursor_shape
