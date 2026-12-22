// DmxChannelMapper implementation - Epic DMX gain bridge (B6).

#include "dmx_channel_mapper.h"

#include <cstdio>

namespace nocturnation {
namespace dal {

namespace {

// Pack the two mask bytes into a single 12-bit tile mask. High nibble
// of mask_hi is reserved (encoders MUST emit 0; decoders MUST NOT read it).
inline uint16_t pack_mask(uint8_t mask_lo, uint8_t mask_hi) {
    return static_cast<uint16_t>(mask_lo)
         | (static_cast<uint16_t>(mask_hi & 0x0F) << 8);
}

// Unpack a 12-bit mask back into the two modifier bytes expected on
// the wire. Mirrors transport::espnow::unpack_repeat_mask so the two
// representations stay in lockstep.
inline void unpack_mask(uint16_t mask, uint8_t& out_lo, uint8_t& out_hi) {
    out_lo = static_cast<uint8_t>(mask & 0xFF);
    out_hi = static_cast<uint8_t>((mask >> 8) & 0x0F);
}

}  // namespace

// ---------------------------------------------------------------------
// Steady-state colour preview
// ---------------------------------------------------------------------

void DmxChannelMapper::preview_rgb(const uint8_t* block,
                                   uint16_t channel_count,
                                   uint8_t& r, uint8_t& g, uint8_t& b) {
    r = g = b = 0;
    if (block == nullptr || channel_count < kActiveChannelsPerBlock) {
        return;
    }

    // Master override takes priority when any of its three channels is
    // non-zero. Mirrors the mapper's emit decision.
    if (block[kMasterR] || block[kMasterG] || block[kMasterB]) {
        r = block[kMasterR];
        g = block[kMasterG];
        b = block[kMasterB];
        return;
    }

    // Otherwise average the twelve per-LED RGBs so the preview reflects
    // the baseline the group's Lume is actually painting.
    uint32_t sr = 0, sg = 0, sb = 0;
    for (uint8_t i = 0; i < kLedCount; ++i) {
        sr += block[kLed1R + i * 3 + 0];
        sg += block[kLed1R + i * 3 + 1];
        sb += block[kLed1R + i * 3 + 2];
    }
    r = static_cast<uint8_t>(sr / kLedCount);
    g = static_cast<uint8_t>(sg / kLedCount);
    b = static_cast<uint8_t>(sb / kLedCount);
}

// ---------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------

DmxChannelMapper::DmxChannelMapper(uint8_t target_group)
    : target_group_(target_group) {
    // target_class held at 0 (all classes) by the DMX bridge - the LD
    // addresses by group, not by surface. Receivers decide per-class.
    std::snprintf(target_, sizeof(target_), "00:%02X",
                  static_cast<unsigned>(target_group_));
}

void DmxChannelMapper::reset() {
    for (uint8_t i = 0; i < kLedCount; ++i) {
        last_led_r_[i] = last_led_g_[i] = last_led_b_[i] = 0;
        last_led_emit_ms_[i] = 0;
        led_seeded_[i] = false;
    }
    master_seeded_        = false;
    last_master_r_ = last_master_g_ = last_master_b_ = 0;
    master_override_on_   = false;
    last_master_emit_ms_  = 0;

    gain_seeded_          = false;
    last_gain_            = transport::espnow::kLightGainUnity;
    last_gain_emit_ms_    = 0;

    pattern_seeded_       = false;
    last_pattern_mask_    = 0;
    last_pattern_r_ = last_pattern_g_ = last_pattern_b_ = 0;
    last_pattern_emit_ms_ = 0;
}

// ---------------------------------------------------------------------
// Frame processing
// ---------------------------------------------------------------------

void DmxChannelMapper::process(const uint8_t* block,
                               uint16_t       channel_count,
                               uint32_t       now_ms,
                               Sink&          sink) {
    if (block == nullptr || channel_count < kActiveChannelsPerBlock) {
        return;
    }

    // Order matters: master-override and per-LED paths are mutually
    // exclusive (master wins when active), gain always applies, and
    // the pattern overlay is layered on top at render time.
    const bool master_active = block[kMasterR] || block[kMasterG]
                             || block[kMasterB];

    if (master_active) {
        maybe_emit_master(block, now_ms, sink);
    } else {
        // Master just turned off this tick? Emit all per-LED frames to
        // restore the baseline the per-LED channels still carry.
        if (master_override_on_) {
            // Force re-emit of every LED. Clearing seeded_ triggers a
            // seed on the next pass; we mark master off so the next
            // maybe_emit_per_led is unambiguous about which path owns
            // the baseline.
            for (uint8_t i = 0; i < kLedCount; ++i) {
                led_seeded_[i] = false;
            }
            master_override_on_ = false;
        }
        maybe_emit_per_led(block, now_ms, sink);
    }

    maybe_emit_gain   (block, now_ms, sink);
    maybe_emit_pattern(block, now_ms, sink);
}

// ---------------------------------------------------------------------
// Per-LED baseline (mode 1 LIGHT_WASH)
// ---------------------------------------------------------------------

void DmxChannelMapper::maybe_emit_per_led(const uint8_t* ch,
                                           uint32_t now_ms,
                                           Sink& sink) {
    for (uint8_t i = 0; i < kLedCount; ++i) {
        const uint8_t r = ch[kLed1R + i * 3 + 0];
        const uint8_t g = ch[kLed1R + i * 3 + 1];
        const uint8_t b = ch[kLed1R + i * 3 + 2];

        const bool changed =
            (r != last_led_r_[i]) || (g != last_led_g_[i]) || (b != last_led_b_[i]);
        if (led_seeded_[i] && !changed) continue;

        if (led_seeded_[i] &&
            (now_ms - last_led_emit_ms_[i]) < kMinEmitGapMs) {
            continue;
        }

        LightWashEvent ev{};
        ev.r1 = r;  ev.g1 = g;  ev.b1 = b;
        ev.r2 = r;  ev.g2 = g;  ev.b2 = b;   // no drift on per-LED
        ev.attack         = 0;
        ev.release        = 0;
        ev.intensity      = 255;             // LD gain owns dimming
        ev.cycle_ms       = 0;
        ev.ttl_seconds    = 0;               // infinite; replaced on next change
        ev.pulse_response = 1;
        ev.led_mode       = 1;               // LedMode::SingleLed
        ev.led_modifier1  = 0;               // chain 0 = all chains
        ev.led_modifier2  = i;               // LED index 0..11
        sink.on_wash(target_, ev);

        last_led_r_[i] = r;  last_led_g_[i] = g;  last_led_b_[i] = b;
        last_led_emit_ms_[i] = now_ms;
        led_seeded_[i] = true;
    }
}

// ---------------------------------------------------------------------
// Group master override (mode 0 LIGHT_WASH)
// ---------------------------------------------------------------------

void DmxChannelMapper::maybe_emit_master(const uint8_t* ch,
                                          uint32_t now_ms,
                                          Sink& sink) {
    const uint8_t r = ch[kMasterR];
    const uint8_t g = ch[kMasterG];
    const uint8_t b = ch[kMasterB];

    const bool changed = !master_seeded_
        || (r != last_master_r_) || (g != last_master_g_) || (b != last_master_b_)
        || !master_override_on_;

    if (!changed) return;
    if (master_seeded_ &&
        (now_ms - last_master_emit_ms_) < kMinEmitGapMs) {
        return;
    }

    LightWashEvent ev{};
    ev.r1 = r;  ev.g1 = g;  ev.b1 = b;
    ev.r2 = r;  ev.g2 = g;  ev.b2 = b;
    ev.attack         = 0;
    ev.release        = 0;
    ev.intensity      = 255;
    ev.cycle_ms       = 0;
    ev.ttl_seconds    = 0;
    ev.pulse_response = 1;
    ev.led_mode       = 0;   // LedMode::All — whole group one colour
    ev.led_modifier1  = 0;
    ev.led_modifier2  = 0;
    sink.on_wash(target_, ev);

    last_master_r_ = r;  last_master_g_ = g;  last_master_b_ = b;
    master_override_on_  = true;
    master_seeded_       = true;
    last_master_emit_ms_ = now_ms;
}

// ---------------------------------------------------------------------
// Group master gain (LIGHT_GAIN)
// ---------------------------------------------------------------------

void DmxChannelMapper::maybe_emit_gain(const uint8_t* ch,
                                        uint32_t now_ms,
                                        Sink& sink) {
    const uint8_t gain = ch[kMasterGain];
    const bool changed = !gain_seeded_ || (gain != last_gain_);
    if (!changed) return;
    if (gain_seeded_ && (now_ms - last_gain_emit_ms_) < kMinEmitGapMs) {
        return;
    }

    sink.on_gain(target_, gain);
    last_gain_         = gain;
    last_gain_emit_ms_ = now_ms;
    gain_seeded_       = true;
}

// ---------------------------------------------------------------------
// Pattern overlay (mode 2 LIGHT_WASH)
// ---------------------------------------------------------------------

void DmxChannelMapper::maybe_emit_pattern(const uint8_t* ch,
                                           uint32_t now_ms,
                                           Sink& sink) {
    const uint16_t mask = pack_mask(ch[kPatternMaskLo], ch[kPatternMaskHi]);
    const uint8_t  r    = ch[kPatternR];
    const uint8_t  g    = ch[kPatternG];
    const uint8_t  b    = ch[kPatternB];

    const bool changed = !pattern_seeded_
        || (mask != last_pattern_mask_)
        || (r != last_pattern_r_) || (g != last_pattern_g_) || (b != last_pattern_b_);
    if (!changed) return;
    if (pattern_seeded_ &&
        (now_ms - last_pattern_emit_ms_) < kMinEmitGapMs) {
        return;
    }

    // Mask zero = "no pattern" - don't emit a mode-2 wash that lights
    // nothing. Still update state so a later non-zero mask fires.
    if (mask == 0) {
        last_pattern_mask_    = 0;
        last_pattern_r_ = r;  last_pattern_g_ = g;  last_pattern_b_ = b;
        pattern_seeded_       = true;
        last_pattern_emit_ms_ = now_ms;
        return;
    }

    uint8_t mod1 = 0, mod2 = 0;
    unpack_mask(mask, mod1, mod2);

    LightWashEvent ev{};
    ev.r1 = r;  ev.g1 = g;  ev.b1 = b;
    ev.r2 = r;  ev.g2 = g;  ev.b2 = b;
    ev.attack         = 0;
    ev.release        = 0;
    ev.intensity      = 255;
    ev.cycle_ms       = 0;
    ev.ttl_seconds    = 0;
    ev.pulse_response = 1;
    ev.led_mode       = 2;   // LedMode::RepeatPattern
    ev.led_modifier1  = mod1;
    ev.led_modifier2  = mod2;
    sink.on_wash(target_, ev);

    last_pattern_mask_    = mask;
    last_pattern_r_ = r;  last_pattern_g_ = g;  last_pattern_b_ = b;
    pattern_seeded_       = true;
    last_pattern_emit_ms_ = now_ms;
}

}  // namespace dal
}  // namespace nocturnation
