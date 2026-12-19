#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace clipper {

constexpr int MIN_CLIP_SECONDS = 30;
constexpr int MAX_CLIP_SECONDS = 300;
constexpr int DURATION_STEP_SECONDS = 15;

inline int clamp_duration(int seconds) {
    return (std::max)(MIN_CLIP_SECONDS, (std::min)(MAX_CLIP_SECONDS, seconds));
}

inline int step_duration(int current_seconds, int steps, int step_size = DURATION_STEP_SECONDS) {
    return clamp_duration(current_seconds + steps * step_size);
}

inline std::string format_duration(double seconds) {
    if (seconds < 0.0) seconds = 0.0;
    int total = static_cast<int>(seconds + 0.5);
    int mins = total / 60;
    int secs = total % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d:%02d", mins, secs);
    return std::string(buf);
}

inline std::string format_bytes(std::size_t bytes) {
    double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    char buf[32];
    if (mb >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", mb / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f MB", mb);
    }
    return std::string(buf);
}

struct Size {
    int width;
    int height;
};

inline Size compute_scaled_size(int src_w, int src_h, int max_width) {
    if (src_w <= 0 || src_h <= 0) {
        return {2, 2};
    }
    int dst_w = src_w;
    int dst_h = src_h;
    if (max_width > 0 && src_w > max_width) {
        double scale = static_cast<double>(max_width) / static_cast<double>(src_w);
        dst_w = (std::max)(2, static_cast<int>(src_w * scale));
        dst_h = (std::max)(2, static_cast<int>(src_h * scale));
    }
    dst_w -= (dst_w % 2);
    dst_h -= (dst_h % 2);
    if (dst_w < 2) dst_w = 2;
    if (dst_h < 2) dst_h = 2;
    return {dst_w, dst_h};
}

struct BufferedFrame {
    double timestamp_sec = 0.0;
    std::vector<uint8_t> jpeg;
};

struct BufferStats {
    std::size_t frame_count = 0;
    std::size_t max_frames = 0;
    std::size_t total_bytes = 0;
    int duration_seconds = 0;
};

class ReplayBuffer {
public:
    ReplayBuffer(int duration_seconds, int fps)
        : fps_(fps > 0 ? fps : 1),
          duration_seconds_(clamp_duration(duration_seconds)),
          max_frames_(static_cast<std::size_t>(duration_seconds_) * static_cast<std::size_t>(fps_)) {}

    void push(double timestamp_sec, std::vector<uint8_t> jpeg) {
        if (jpeg.empty()) return;
        std::lock_guard<std::mutex> lock(mutex_);
        while (frames_.size() >= max_frames_ && !frames_.empty()) {
            total_bytes_ -= frames_.front().jpeg.size();
            frames_.pop_front();
        }
        total_bytes_ += jpeg.size();
        frames_.push_back(BufferedFrame{timestamp_sec, std::move(jpeg)});
    }

    // Resizes max_frames_ dynamically while preserving the most recent captured frames.
    int set_duration(int duration_seconds) {
        int clamped = clamp_duration(duration_seconds);
        std::size_t new_max = static_cast<std::size_t>(clamped) * static_cast<std::size_t>(fps_);
        std::lock_guard<std::mutex> lock(mutex_);
        duration_seconds_ = clamped;
        max_frames_ = new_max;
        while (frames_.size() > max_frames_ && !frames_.empty()) {
            total_bytes_ -= frames_.front().jpeg.size();
            frames_.pop_front();
        }
        return clamped;
    }

    // Clears all buffered frames and releases backing deque storage immediately.
    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::deque<BufferedFrame>().swap(frames_);
        total_bytes_ = 0;
    }

    std::vector<BufferedFrame> snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::vector<BufferedFrame>(frames_.begin(), frames_.end());
    }

    BufferStats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return BufferStats{frames_.size(), max_frames_, total_bytes_, duration_seconds_};
    }

private:
    mutable std::mutex mutex_;
    int fps_;
    int duration_seconds_;
    std::size_t max_frames_;
    std::deque<BufferedFrame> frames_;
    std::size_t total_bytes_ = 0;
};

struct Clip {
    int id = 0;
    std::string name;
    std::string created_at;
    double duration_s = 0.0;
    double fps = 12.0;
    std::vector<BufferedFrame> frames;
    std::size_t size_bytes = 0;

    std::string display_label() const {
        return name + " - " + created_at + " (" + format_duration(duration_s) + ")";
    }
};

class ClipLibrary {
public:
    const Clip* add_clip(const std::string& created_at,
                         std::vector<BufferedFrame> frames,
                         double fallback_fps) {
        if (frames.empty()) return nullptr;

        double safe_fps = fallback_fps > 1.0 ? fallback_fps : 12.0;
        double elapsed = frames.back().timestamp_sec - frames.front().timestamp_sec;
        double effective_fps = safe_fps;
        double duration_s = static_cast<double>(frames.size()) / safe_fps;

        if (elapsed > 0.5 && frames.size() > 1) {
            effective_fps = static_cast<double>(frames.size() - 1) / elapsed;
            effective_fps = (std::max)(1.0, (std::min)(safe_fps * 1.5, effective_fps));
            duration_s = elapsed;
        }

        std::size_t bytes = 0;
        for (const auto& f : frames) {
            bytes += f.jpeg.size();
        }

        Clip clip;
        clip.id = next_id_++;
        clip.name = "Clip " + std::to_string(clip.id);
        clip.created_at = created_at;
        clip.duration_s = duration_s;
        clip.fps = effective_fps;
        clip.frames = std::move(frames);
        clip.size_bytes = bytes;

        clips_.push_back(std::move(clip));
        return &clips_.back();
    }

    std::size_t remove_clip(std::size_t index) {
        if (index >= clips_.size()) return 0;
        std::size_t freed = clips_[index].size_bytes;
        clips_.erase(clips_.begin() + static_cast<std::ptrdiff_t>(index));
        return freed;
    }

    const Clip* get_clip(std::size_t index) const {
        if (index >= clips_.size()) return nullptr;
        return &clips_[index];
    }

    std::size_t count() const { return clips_.size(); }

    std::size_t total_bytes() const {
        std::size_t sum = 0;
        for (const auto& c : clips_) {
            sum += c.size_bytes;
        }
        return sum;
    }

private:
    int next_id_ = 1;
    std::vector<Clip> clips_;
};

}  // namespace clipper
