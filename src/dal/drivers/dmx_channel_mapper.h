// DmxChannelMapper - turns one 45-channel DMX block into
// LIGHT_WASH (mode 0/1/2) + LIGHT_GAIN wire events for one
// `target_group`.
//
// Epic DMX gain bridge (replaces the Epic 7 "universe 1" 40-ch
// pulse-and-wash layout). Each mapper instance owns ONE block of the
// DMX universe:
//
//   Universe addresses 1-45     -> mapper(0) -> target_group=1
//   Universe addresses 46-90    -> mapper(1) -> target_group=2
//   Universe addresses 91-135   -> mapper(2) -> target_group=3
//   Universe addresses 136-180  -> mapper(3) -> target_group=4
//   Universe addresses 181-225  -> mapper(4) -> target_group=5
//   Universe addresses 226-270  -> mapper(5) -> target_group=6
//   Universe addresses 271-315  -> mapper(6) -> target_group=7
//   Universe addresses 316-360  -> mapper(7) -> target_group=8
//
// 8 groups × 45 ch = 360 ch used. Addresses 361-508 are reserved for
// future FX expansion; addresses 509-510 are the global block (grand
// master + blackout) owned by DmxBridgeMode.
//
// Per-block channel layout (offsets within the block; the block's
// channel 1 is offset 0):
//
//   Off   Group                 Name                 Emits as
//   ---   -------------------   ------------------   -------------------------
//   0-35  Per-LED RGB (12 × 3)  LED1 R, G, B,        Mode 1 LIGHT_WASH per
//                                 LED2 R, G, B, …     LED on channel change.
//                                 LED12 R, G, B      Scene-setting; infrequent.
//
//   36-38 Group master RGB      Master R, G, B       Mode 0 LIGHT_WASH when
//                                                     ANY of these is non-zero,
//                                                     replacing the per-LED
//                                                     baseline for this group.
//                                                     All three zero → the
//                                                     per-LED path owns the
//                                                     baseline.
//
//   39    Group master gain     Gain                 LIGHT_GAIN frame on
//                                                     change. 128 = unity;
//                                                     0 = black; > 128 =
//                                                     overdrive (Lume-side
//                                                     USB-detect gate honours
//                                                     or clamps).
//
//   40-41 Pattern mask          Mask Lo, Mask Hi     12-bit tile mask (low 8
//                                                     + low 4 nibble of high).
//                                                     Non-zero mask + colour
//                                                     change → Mode 2
//                                                     LIGHT_WASH overlay.
//                                                     Mask zero → no pattern.
//   42-44 Pattern RGB           Patt R, G, B
//
// LIGHT_WASH_END is not emitted from inside the mapper; the bridge
// mode emits it on mode exit so the fleet's release behaviour is
// consistent.

#pragma once

#include <cstddef>
#include <cstdint>

#include "dal/dal.h"
#include "transport/espnow/frame.h"   // kLightGainUnity

namespace nocturnation {
namespace dal {

class DmxChannelMapper {
public:
    static constexpr uint16_t kActiveChannelsPerBlock = 45;

    // Channel indices within the block (zero-indexed).
    enum BlockChannel : uint8_t {
        kLed1R = 0,    kLed1G = 1,    kLed1B = 2,
        kLed2R = 3,    kLed2G = 4,    kLed2B = 5,
        kLed3R = 6,    kLed3G = 7,    kLed3B = 8,
        kLed4R = 9,    kLed4G = 10,   kLed4B = 11,
        kLed5R = 12,   kLed5G = 13,   kLed5B = 14,
        kLed6R = 15,   kLed6G = 16,   kLed6B = 17,
        kLed7R = 18,   kLed7G = 19,   kLed7B = 20,
        kLed8R = 21,   kLed8G = 22,   kLed8B = 23,
        kLed9R = 24,   kLed9G = 25,   kLed9B = 26,
        kLed10R = 27,  kLed10G = 28,  kLed10B = 29,
        kLed11R = 30,  kLed11G = 31,  kLed11B = 32,
        kLed12R = 33,  kLed12G = 34,  kLed12B = 35,

        kMasterR         = 36,
        kMasterG         = 37,
        kMasterB         = 38,
        kMasterGain      = 39,

        kPatternMaskLo   = 40,
        kPatternMaskHi   = 41,
        kPatternR        = 42,
        kPatternG        = 43,
        kPatternB        = 44,
    };

    // Block semantic constants.
    static constexpr uint8_t  kLedCount             = 12;
    static constexpr uint16_t kPatternMaskWidthBits = 12;
    static constexpr uint16_t kPatternMaskMax       = (1u << kPatternMaskWidthBits) - 1u;

    // Debounce floor: no block emits more than once per this window per
    // emission kind (per-LED, master override, gain, pattern each have
    // their own debounce). Matches the old mapper's kMinWashEmitGapMs
    // of 50 ms — keeps wire traffic within the fleet's 20 Hz ceiling
    // even during a slider drag.
    static constexpr uint32_t kMinEmitGapMs = 50;

    // Sink that the mapper calls to deliver events. Concrete sinks at
    // DmxBridgeMode forward to DAL::render_wash / DAL::render_gain
    // with the target string the mapper provides ("00:XX" per group).
    class Sink {
    public:
        virtual ~Sink() = default;
        virtual void on_wash(const char* target, const LightWashEvent& ev) = 0;
        // Per-group live gain. Emits a LIGHT_GAIN frame carrying the
        // u8 multiplier (128 = unity; 0 = black; > 128 = overdrive).
        virtual void on_gain(const char* target, uint8_t gain) = 0;
    };

    // Construct for a specific target_group (1..8 in the gain-universe
    // layout; the mapper itself doesn't enforce the upper bound - the
    // bridge mode picks the groups that get instantiated).
    explicit DmxChannelMapper(uint8_t target_group);

    // Reset per-block state. Does NOT change target_group.
    void reset();

    // Process this block's current channel state. `block` points at
    // the slice's first channel (zero-indexed); `channel_count` is the
    // slice size. Slices shorter than kActiveChannelsPerBlock are a
    // no-op. `now_ms` drives the per-emission-kind debounce.
    void process(const uint8_t* block,
                 uint16_t       channel_count,
                 uint32_t       now_ms,
                 Sink&          sink);

    uint8_t     target_group() const { return target_group_; }
    const char* target()       const { return target_; }

    // Steady-state colour this block currently commands - used by the
    // AtomS3R Director's on-screen fleet-colour box. If the master RGB
    // override is non-zero returns that colour; otherwise returns an
    // average of the twelve per-LED RGBs. Short/null slices yield black.
    static void preview_rgb(const uint8_t* block, uint16_t channel_count,
                            uint8_t& r, uint8_t& g, uint8_t& b);

private:
    uint8_t target_group_;
    char    target_[6];  // "00:XX\0"

    // Per-LED tracking. One last-emitted RGB per LED, one debounce
    // deadline per LED. 12 LEDs; index 0 = LED1.
    uint8_t  last_led_r_[kLedCount]        = {};
    uint8_t  last_led_g_[kLedCount]        = {};
    uint8_t  last_led_b_[kLedCount]        = {};
    uint32_t last_led_emit_ms_[kLedCount]  = {};
    bool     led_seeded_[kLedCount]        = {};

    // Master override tracking.
    bool     master_seeded_        = false;
    uint8_t  last_master_r_        = 0;
    uint8_t  last_master_g_        = 0;
    uint8_t  last_master_b_        = 0;
    bool     master_override_on_   = false;   // mirrors "any channel non-zero"
    uint32_t last_master_emit_ms_  = 0;

    // Gain tracking.
    bool     gain_seeded_          = false;
    uint8_t  last_gain_            = transport::espnow::kLightGainUnity;
    uint32_t last_gain_emit_ms_    = 0;

    // Pattern tracking.
    bool     pattern_seeded_       = false;
    uint16_t last_pattern_mask_    = 0;
    uint8_t  last_pattern_r_       = 0;
    uint8_t  last_pattern_g_       = 0;
    uint8_t  last_pattern_b_       = 0;
    uint32_t last_pattern_emit_ms_ = 0;

    // Helpers.
    void maybe_emit_per_led(const uint8_t* ch, uint32_t now_ms, Sink& sink);
    void maybe_emit_master (const uint8_t* ch, uint32_t now_ms, Sink& sink);
    void maybe_emit_gain   (const uint8_t* ch, uint32_t now_ms, Sink& sink);
    void maybe_emit_pattern(const uint8_t* ch, uint32_t now_ms, Sink& sink);
};

}  // namespace dal
}  // namespace nocturnation
