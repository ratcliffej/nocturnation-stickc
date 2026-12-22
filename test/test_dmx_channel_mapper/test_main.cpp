// Host tests for DmxChannelMapper (Epic DMX gain bridge B6).
//
// Layout: 45 channels per block.
//   0-35  12 × per-LED RGB → Mode 1 LIGHT_WASH per changed LED
//   36-38 Group master RGB → Mode 0 LIGHT_WASH override
//   39    Group master gain → LIGHT_GAIN frame
//   40-41 Pattern mask (12-bit) / 42-44 pattern RGB → Mode 2 LIGHT_WASH

#include <cstdint>
#include <cstring>
#include <vector>
#include <unity.h>

#include "dal/drivers/dmx_channel_mapper.h"
#include "transport/espnow/frame.h"   // kLightGainUnity

using nocturnation::dal::DmxChannelMapper;
using nocturnation::dal::LightWashEvent;

void setUp(void) {}
void tearDown(void) {}

namespace {

struct RecordedWash {
    std::string    target;
    LightWashEvent ev;
};
struct RecordedGain {
    std::string target;
    uint8_t     gain;
};

class RecordingSink : public DmxChannelMapper::Sink {
public:
    std::vector<RecordedWash> washes;
    std::vector<RecordedGain> gains;

    void on_wash(const char* target, const LightWashEvent& ev) override {
        washes.push_back({target, ev});
    }
    void on_gain(const char* target, uint8_t gain) override {
        gains.push_back({target, gain});
    }
    void clear() { washes.clear(); gains.clear(); }
};

static constexpr uint16_t kBlockSize = DmxChannelMapper::kActiveChannelsPerBlock;

std::vector<uint8_t> blank_block() {
    return std::vector<uint8_t>(kBlockSize, 0);
}

// Count how many washes in `recorded` match a specific led_mode.
size_t count_mode(const std::vector<RecordedWash>& ws, uint8_t mode) {
    size_t n = 0;
    for (const auto& w : ws) {
        if (w.ev.led_mode == mode) ++n;
    }
    return n;
}

}  // namespace

// ---------------------------------------------------------------------------
// Target string
// ---------------------------------------------------------------------------

static void test_target_string_format(void) {
    DmxChannelMapper m(5);
    TEST_ASSERT_EQUAL_STRING("00:05", m.target());
    TEST_ASSERT_EQUAL_UINT8(5, m.target_group());
}

// ---------------------------------------------------------------------------
// Per-LED baseline (mode 1 LIGHT_WASH)
// ---------------------------------------------------------------------------

static void test_first_pass_emits_one_wash_per_led(void) {
    // Seeding emits a mode-1 wash for every LED (12 of them) with the
    // current colour, even if that colour is (0,0,0).
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    m.process(block.data(), kBlockSize, /*now_ms=*/0, sink);

    TEST_ASSERT_EQUAL_UINT32(12, count_mode(sink.washes, 1));
    // No master override seeded (all 0 → path is per-LED).
    TEST_ASSERT_EQUAL_UINT32(0, count_mode(sink.washes, 0));
    // Each mode-1 wash addresses a distinct LED index.
    bool seen[12] = {};
    for (const auto& w : sink.washes) {
        if (w.ev.led_mode == 1) {
            TEST_ASSERT_TRUE(w.ev.led_modifier2 < 12);
            seen[w.ev.led_modifier2] = true;
        }
    }
    for (int i = 0; i < 12; ++i) TEST_ASSERT_TRUE(seen[i]);
}

static void test_single_led_change_emits_only_that_led(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    m.process(block.data(), kBlockSize, 0, sink);
    sink.clear();

    // Change LED 7 (offset 18/19/20 = kLed7R/G/B) to red.
    block[DmxChannelMapper::kLed7R] = 200;
    m.process(block.data(), kBlockSize, 200, sink);

    TEST_ASSERT_EQUAL_UINT32(1, count_mode(sink.washes, 1));
    TEST_ASSERT_EQUAL_UINT8(6, sink.washes[0].ev.led_modifier2);  // 0-indexed LED 7
    TEST_ASSERT_EQUAL_UINT8(200, sink.washes[0].ev.r1);
    TEST_ASSERT_EQUAL_UINT8(0,   sink.washes[0].ev.g1);
    TEST_ASSERT_EQUAL_UINT8(255, sink.washes[0].ev.intensity);
}

// ---------------------------------------------------------------------------
// Group master override (mode 0 LIGHT_WASH)
// ---------------------------------------------------------------------------

static void test_master_override_emits_mode_0_wash(void) {
    DmxChannelMapper m(2);
    RecordingSink sink;
    auto block = blank_block();
    block[DmxChannelMapper::kMasterR] = 100;
    block[DmxChannelMapper::kMasterG] = 50;
    block[DmxChannelMapper::kMasterB] = 25;
    m.process(block.data(), kBlockSize, 0, sink);

    // Master wins - no per-LED emissions, one mode-0 wash.
    TEST_ASSERT_EQUAL_UINT32(1, count_mode(sink.washes, 0));
    TEST_ASSERT_EQUAL_UINT32(0, count_mode(sink.washes, 1));
    const auto& w = sink.washes[0];
    TEST_ASSERT_EQUAL_STRING("00:02", w.target.c_str());
    TEST_ASSERT_EQUAL_UINT8(100, w.ev.r1);
    TEST_ASSERT_EQUAL_UINT8(50,  w.ev.g1);
    TEST_ASSERT_EQUAL_UINT8(25,  w.ev.b1);
}

static void test_master_off_falls_back_to_per_led(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    // Enter master mode.
    block[DmxChannelMapper::kMasterR] = 100;
    m.process(block.data(), kBlockSize, 0, sink);
    sink.clear();

    // Clear master; per-LED path takes over, re-emits all 12.
    block[DmxChannelMapper::kMasterR] = 0;
    m.process(block.data(), kBlockSize, 200, sink);
    TEST_ASSERT_EQUAL_UINT32(12, count_mode(sink.washes, 1));
    TEST_ASSERT_EQUAL_UINT32(0,  count_mode(sink.washes, 0));
}

// ---------------------------------------------------------------------------
// Gain (LIGHT_GAIN)
// ---------------------------------------------------------------------------

static void test_gain_seeded_on_first_pass(void) {
    DmxChannelMapper m(3);
    RecordingSink sink;
    auto block = blank_block();
    block[DmxChannelMapper::kMasterGain] = 128;
    m.process(block.data(), kBlockSize, 0, sink);
    TEST_ASSERT_EQUAL_UINT32(1, sink.gains.size());
    TEST_ASSERT_EQUAL_STRING("00:03", sink.gains[0].target.c_str());
    TEST_ASSERT_EQUAL_UINT8(128, sink.gains[0].gain);
}

static void test_gain_change_emits_new_frame(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    block[DmxChannelMapper::kMasterGain] = 128;
    m.process(block.data(), kBlockSize, 0, sink);
    sink.clear();

    block[DmxChannelMapper::kMasterGain] = 200;   // overdrive
    m.process(block.data(), kBlockSize, 200, sink);
    TEST_ASSERT_EQUAL_UINT32(1, sink.gains.size());
    TEST_ASSERT_EQUAL_UINT8(200, sink.gains[0].gain);
}

static void test_gain_unchanged_does_not_reemit(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    block[DmxChannelMapper::kMasterGain] = 128;
    m.process(block.data(), kBlockSize, 0, sink);
    sink.clear();

    m.process(block.data(), kBlockSize, 200, sink);
    TEST_ASSERT_EQUAL_UINT32(0, sink.gains.size());
}

// ---------------------------------------------------------------------------
// Pattern overlay (mode 2 LIGHT_WASH)
// ---------------------------------------------------------------------------

static void test_pattern_mask_non_zero_emits_mode_2_wash(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    // Mask 0x0A5 = 0b000010100101 → light LEDs at positions 0, 2, 5, 7.
    block[DmxChannelMapper::kPatternMaskLo] = 0xA5;
    block[DmxChannelMapper::kPatternMaskHi] = 0x00;
    block[DmxChannelMapper::kPatternR]      = 255;
    block[DmxChannelMapper::kPatternG]      = 128;
    block[DmxChannelMapper::kPatternB]      = 0;
    m.process(block.data(), kBlockSize, 0, sink);

    TEST_ASSERT_EQUAL_UINT32(1, count_mode(sink.washes, 2));
    // Find the mode-2 wash and inspect it.
    for (const auto& w : sink.washes) {
        if (w.ev.led_mode == 2) {
            TEST_ASSERT_EQUAL_UINT8(0xA5, w.ev.led_modifier1);
            TEST_ASSERT_EQUAL_UINT8(0x00, w.ev.led_modifier2);
            TEST_ASSERT_EQUAL_UINT8(255,  w.ev.r1);
            TEST_ASSERT_EQUAL_UINT8(128,  w.ev.g1);
            TEST_ASSERT_EQUAL_UINT8(0,    w.ev.b1);
        }
    }
}

static void test_pattern_mask_zero_does_not_emit(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    // Mask stays 0; colour set.
    block[DmxChannelMapper::kPatternR] = 255;
    m.process(block.data(), kBlockSize, 0, sink);
    TEST_ASSERT_EQUAL_UINT32(0, count_mode(sink.washes, 2));
}

static void test_pattern_mask_high_nibble_only_four_bits(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    // Full 12-bit mask: low byte 0xFF, high nibble 0x0F → 0x0FFF.
    // Upper 4 bits of mask_hi must be ignored.
    block[DmxChannelMapper::kPatternMaskLo] = 0xFF;
    block[DmxChannelMapper::kPatternMaskHi] = 0xFF;   // top nibble ignored
    block[DmxChannelMapper::kPatternR]      = 10;
    m.process(block.data(), kBlockSize, 0, sink);

    for (const auto& w : sink.washes) {
        if (w.ev.led_mode == 2) {
            TEST_ASSERT_EQUAL_UINT8(0xFF, w.ev.led_modifier1);
            TEST_ASSERT_EQUAL_UINT8(0x0F, w.ev.led_modifier2);   // low 4 bits only
        }
    }
}

// ---------------------------------------------------------------------------
// Short-buffer defence
// ---------------------------------------------------------------------------

static void test_short_slice_is_noop(void) {
    DmxChannelMapper m(1);
    RecordingSink sink;
    auto block = blank_block();
    m.process(block.data(), /*channel_count=*/kBlockSize - 1, 0, sink);
    TEST_ASSERT_EQUAL_UINT32(0, sink.washes.size());
    TEST_ASSERT_EQUAL_UINT32(0, sink.gains.size());
}

// ---------------------------------------------------------------------------
// Preview
// ---------------------------------------------------------------------------

static void test_preview_master_override(void) {
    auto block = blank_block();
    block[DmxChannelMapper::kMasterR] = 200;
    block[DmxChannelMapper::kMasterG] = 100;
    block[DmxChannelMapper::kMasterB] = 50;
    uint8_t r = 0, g = 0, b = 0;
    DmxChannelMapper::preview_rgb(block.data(), kBlockSize, r, g, b);
    TEST_ASSERT_EQUAL_UINT8(200, r);
    TEST_ASSERT_EQUAL_UINT8(100, g);
    TEST_ASSERT_EQUAL_UINT8(50,  b);
}

static void test_preview_per_led_average(void) {
    auto block = blank_block();
    // Half the LEDs red at 200, half black. Average R = 100.
    for (uint8_t i = 0; i < 6; ++i) {
        block[DmxChannelMapper::kLed1R + i * 3] = 200;
    }
    uint8_t r = 0, g = 0, b = 0;
    DmxChannelMapper::preview_rgb(block.data(), kBlockSize, r, g, b);
    TEST_ASSERT_EQUAL_UINT8(100, r);
    TEST_ASSERT_EQUAL_UINT8(0,   g);
    TEST_ASSERT_EQUAL_UINT8(0,   b);
}

// ---------------------------------------------------------------------------
// Target isolation
// ---------------------------------------------------------------------------

static void test_two_mappers_isolate_state(void) {
    DmxChannelMapper m1(1), m2(2);
    RecordingSink sink;
    auto block = blank_block();

    // Seed both with a different gain.
    block[DmxChannelMapper::kMasterGain] = 128;
    m1.process(block.data(), kBlockSize, 0, sink);
    block[DmxChannelMapper::kMasterGain] = 200;
    m2.process(block.data(), kBlockSize, 0, sink);

    // Each should have emitted its own LIGHT_GAIN with its own target.
    bool saw_g1 = false, saw_g2 = false;
    for (const auto& g : sink.gains) {
        if (g.target == "00:01") { TEST_ASSERT_EQUAL_UINT8(128, g.gain); saw_g1 = true; }
        if (g.target == "00:02") { TEST_ASSERT_EQUAL_UINT8(200, g.gain); saw_g2 = true; }
    }
    TEST_ASSERT_TRUE(saw_g1);
    TEST_ASSERT_TRUE(saw_g2);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_target_string_format);
    RUN_TEST(test_first_pass_emits_one_wash_per_led);
    RUN_TEST(test_single_led_change_emits_only_that_led);
    RUN_TEST(test_master_override_emits_mode_0_wash);
    RUN_TEST(test_master_off_falls_back_to_per_led);
    RUN_TEST(test_gain_seeded_on_first_pass);
    RUN_TEST(test_gain_change_emits_new_frame);
    RUN_TEST(test_gain_unchanged_does_not_reemit);
    RUN_TEST(test_pattern_mask_non_zero_emits_mode_2_wash);
    RUN_TEST(test_pattern_mask_zero_does_not_emit);
    RUN_TEST(test_pattern_mask_high_nibble_only_four_bits);
    RUN_TEST(test_short_slice_is_noop);
    RUN_TEST(test_preview_master_override);
    RUN_TEST(test_preview_per_led_average);
    RUN_TEST(test_two_mappers_isolate_state);
    return UNITY_END();
}
