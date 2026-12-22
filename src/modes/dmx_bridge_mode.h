// DmxBridgeMode - Epic 7 B3.
//
// The Stick acts as an Enttec DMX USB Pro receiver: a laptop running
// QLC+ writes DMX frames down the USB-C cable, the mode parses the
// Enttec Pro framing (B1), interprets the 12-channel-per-Lume-group
// fixture layout (B2), and broadcasts the resulting LIGHT_PULSE /
// LIGHT_WASH events over ESP-NOW to the fleet.
//
// Wholly mutually exclusive with Director / Show mode: only one
// surface drives the wire at a time. Mode entry switches Serial off
// the 115 200 console rate to 921 600 (the Enttec Pro standard); mode
// exit restores the console + emits LIGHT_WASH_END to clear the wash
// the LD left on the fleet.
//
// LCD chrome (heritage Notion Epic 7 AC): "DMX Active" / "DMX Idle"
// header, last-frame age, total bytes read, frame counter. The LCD is
// pure UI here - no lighting visualisation on the Stick's own screen
// while in DMX mode (the wire output is the visual; the Stick is the
// fixture).

#pragma once

#include "modes/mode_machine.h"
#include "dal/drivers/dmx_channel_mapper.h"
#include "dal/drivers/dmx_input_parser.h"

namespace nocturnation {
namespace modes {

class DmxBridgeMode : public Mode {
public:
    DmxBridgeMode();

    ModeId       id()   const override { return ModeId::DmxBridge; }
    const char*  name() const override { return "DMX Bridge"; }

    void enter() override;
    void exit()  override;
    void loop_tick() override;
    void on_button_event(const dal::ButtonPressEvent& ev) override;

    // LCD redraw cadence; matches other modes.
    static constexpr uint32_t kDrawIntervalMs = 100;

    // "DMX Idle" threshold: how long since the last DMX activity before
    // the status flips to idle. Set generously - the loop can stall the
    // serial/UDP poll for a few hundred ms while it fans a frame out over
    // ESP-NOW, so a tight window briefly reads "idle" even when the console
    // is streaming continuously (the flap reported on the bench). 1500 ms
    // absorbs that worst-case poll gap while still flagging a real stop.
    static constexpr uint32_t kIdleAfterMs = 1500;

    // B7: per-group block layout. The DMX universe is sliced into
    // seven uniform 40-channel blocks (broadcast + 6 groups). Each
    // DMX gain bridge layout (Epic DMX gain bridge). 8 groups × 45 ch
    // = 360 ch used of the 512-channel universe. Addresses 361-508 are
    // reserved for future FX expansion; 509-510 are the global block
    // (grand master + blackout) owned here, not by any mapper. Per-
    // block layout is in dmx_channel_mapper.h.
    //
    //   Addresses 1-45     -> group 1
    //   Addresses 46-90    -> group 2
    //   Addresses 91-135   -> group 3
    //   Addresses 136-180  -> group 4
    //   Addresses 181-225  -> group 5
    //   Addresses 226-270  -> group 6
    //   Addresses 271-315  -> group 7
    //   Addresses 316-360  -> group 8
    //   Addresses 509-510  -> global: grand master, blackout
    static constexpr size_t kBlockCount = 8;

    // Base offset of each block in the parser's 0-indexed channel
    // buffer (universe[0] = DMX channel 1). 45 ch per block.
    static constexpr uint16_t kBlockBase[kBlockCount] = {
        0,     // group 1: addresses 1..45
        45,    // group 2
        90,    // group 3
        135,   // group 4
        180,   // group 5
        225,   // group 6
        270,   // group 7
        315,   // group 8 - last DMX channel is 360
    };

    static constexpr uint16_t kBlockSize[kBlockCount] = {
        45, 45, 45, 45, 45, 45, 45, 45,
    };

    // Global block (grand master + blackout). 1-indexed DMX addresses
    // 509 (grand master) and 510 (blackout) → 0-indexed universe bytes
    // kGrandMasterOffset and kBlackoutOffset.
    static constexpr uint16_t kGrandMasterOffset = 508;  // DMX ch 509
    static constexpr uint16_t kBlackoutOffset    = 509;  // DMX ch 510
    static constexpr uint8_t  kBlackoutThreshold = 128;  // >= this = blackout on

private:
    // One mapper per addressable group. Construction order matches
    // kBlockBase; each mapper is initialised with its target_group.
    dal::DmxChannelMapper mapper_g1_;
    dal::DmxChannelMapper mapper_g2_;
    dal::DmxChannelMapper mapper_g3_;
    dal::DmxChannelMapper mapper_g4_;
    dal::DmxChannelMapper mapper_g5_;
    dal::DmxChannelMapper mapper_g6_;
    dal::DmxChannelMapper mapper_g7_;
    dal::DmxChannelMapper mapper_g8_;

    // Global-block change detection. Tracked here (not in a mapper)
    // because grand master and blackout apply across all groups.
    bool    global_seeded_      = false;
    uint8_t last_grand_master_  = 0;
    bool    last_blackout_on_   = false;
    uint32_t last_global_emit_ms_ = 0;
    static constexpr uint32_t kMinGlobalEmitGapMs = 50;

    // Process the global block. On grand-master or blackout change,
    // broadcasts a LIGHT_GAIN to target "00:00" (all classes, all
    // groups) with the effective fleet gain. Blackout dominates grand
    // master (gain = 0 when blackout on). This is a cheap short-circuit
    // path: a per-group gain the LD then sets will override it when it
    // arrives, exactly as a DMX desk works.
    void run_global_block(const uint8_t* universe_buf, uint16_t copied,
                          uint32_t now);

    // Indexed access for iteration in loop_tick().
    dal::DmxChannelMapper* mapper_at(size_t i);

    // Fan one freshly-parsed DMX frame across all 7 mapper blocks.
    // Reads the parser slice in `universe_buf`, applies per-block
    // change detection (the mapper does the actual work), and emits
    // only for blocks whose channels moved. `copied` is the parser's
    // returned channel count from copy_dmx_channels().
    void run_mappers(const uint8_t* universe_buf,
                     uint16_t copied,
                     uint32_t now);

    // Per-FrameComplete callback. Wired into DmxUsbCdcAdapter::poll() so
    // every parsed frame is acted on inline - the universe path stays
    // "after poll, last-wins" (semantically correct), but label 0x10
    // passthrough fires here so a passthrough sandwiched between two
    // universes in one drain cycle is no longer dropped. See loop_tick
    // for the bug rationale.
    void on_parsed_frame(const dal::DmxInputParser& parser);
    static void on_parsed_frame_thunk(void* user, const dal::DmxInputParser& parser) {
        static_cast<DmxBridgeMode*>(user)->on_parsed_frame(parser);
    }

    // Buffer reused across ticks. Full 512 bytes so the global block
    // at 509-510 is reachable alongside the 8 group blocks at 1-360.
    static constexpr uint16_t kUniverseBufferSize = 512;

    // Target the bridge LIGHT_WASH_END's at on mode exit so the wash
    // is cleared on EVERY group, not just broadcast. "00:00" reaches
    // all Lumes regardless of configured group via target_group=0.
    static constexpr const char* kExitClearTarget = "00:00";

    // Mode-active state for the LCD + lifecycle. The adapter itself
    // lives in a local-static accessor in the .cpp (Arduino-only;
    // native build skips it) to avoid static-init dependencies on
    // the global Serial.
    bool      active_              = false;
    uint32_t  enter_ms_             = 0;
    uint32_t  last_draw_ms_        = 0;
    uint32_t  last_frame_seen_ms_  = 0;
    uint32_t  last_frame_count_    = 0;

    // Universe slice cache. Refilled from the parser's last_payload on
    // every tick that sees a fresh frame; passed to all 10 mappers.
    uint8_t   universe_[kUniverseBufferSize] = {0};

    void draw_status();

    // Drive a headless board's onboard RGB status LED (AtomS3-PoE) with a
    // red/purple/amber/green diagnostic scheme. Compiles to a no-op where
    // there's no such LED. `active` = DMX is flowing right now; the rest of
    // the health (W5500, link, ESP-NOW) is queried inside.
    void update_status_led(bool active);

    // AtomS3R Director dashboard: health banner + IP/universe/channel/
    // frame vitals on top, the 27-channel broadcast-block DMX preview and
    // the fleet-colour box below. Compiles to a no-op on non-Ethernet
    // builds; at runtime it returns immediately on Directors without a
    // panel (the Lite keeps LED-only status).
    void draw_screen_dashboard(bool active);
};

}  // namespace modes
}  // namespace nocturnation
