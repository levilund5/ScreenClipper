#include "clipper_core.hpp"

#include <cassert>
#include <iostream>
#include <vector>

int main() {
    // 1. Duration helpers
    assert(clipper::format_duration(30) == "0:30");
    assert(clipper::format_duration(120) == "2:00");
    assert(clipper::format_duration(300) == "5:00");
    assert(clipper::clamp_duration(10) == 30);
    assert(clipper::clamp_duration(999) == 300);
    assert(clipper::step_duration(120, 1) == 135);
    assert(clipper::step_duration(30, -1) == 30);
    assert(clipper::step_duration(300, 1) == 300);

    // 2. Scaling helper (even dimensions, preserves aspect ratio)
    auto sz = clipper::compute_scaled_size(1920, 1080, 960);
    assert(sz.width == 960 && sz.height == 540);
    assert(sz.width % 2 == 0 && sz.height % 2 == 0);
    auto native = clipper::compute_scaled_size(800, 600, 960);
    assert(native.width == 800 && native.height == 600);

    // 3. ReplayBuffer push + dynamic resize preserving most recent frames
    clipper::ReplayBuffer buf(60, 2);  // max_frames = 120
    for (int i = 0; i < 120; ++i) {
        std::vector<uint8_t> data(10, static_cast<uint8_t>(i));
        buf.push(static_cast<double>(i), std::move(data));
    }
    auto st1 = buf.stats();
    assert(st1.frame_count == 120 && st1.max_frames == 120 && st1.total_bytes == 1200);

    // Shrink to 30s (60 frames) -> keeps frames 60..119
    assert(buf.set_duration(30) == 30);
    auto snap = buf.snapshot();
    auto st2 = buf.stats();
    assert(st2.frame_count == 60 && st2.max_frames == 60 && st2.total_bytes == 600);
    assert(snap.front().jpeg[0] == 60 && snap.back().jpeg[0] == 119);

    // Grow to 300s (600 frames) -> keeps all 60 frames
    assert(buf.set_duration(300) == 300);
    auto st3 = buf.stats();
    assert(st3.frame_count == 60 && st3.max_frames == 600 && st3.total_bytes == 600);

    // 4. ClipLibrary add / label / delete
    clipper::ClipLibrary lib;
    const auto* c1 = lib.add_clip("19:45:12", snap, 2.0);
    assert(c1 != nullptr);
    assert(c1->name == "Clip 1");
    assert(c1->created_at == "19:45:12");
    assert(c1->size_bytes == 600);
    assert(lib.count() == 1 && lib.total_bytes() == 600);
    assert(c1->display_label().find("Clip 1 - 19:45:12") == 0);

    std::size_t freed = lib.remove_clip(0);
    assert(freed == 600 && lib.count() == 0 && lib.total_bytes() == 0);

    // 5. ReplayBuffer clear() frees frames and byte counter
    buf.clear();
    auto st4 = buf.stats();
    assert(st4.frame_count == 0 && st4.total_bytes == 0 && st4.max_frames == 600);
    assert(buf.snapshot().empty());

    std::cout << "OK: All C++17 clipper_core tests passed!\n";
    return 0;
}
