// ============================================================================
//  controller_rg353m.h — the Anbernic RG353M (RG353MP) gamepad key map.
//  ---------------------------------------------------------------------------
//  The on-board gamepad device (EVIOCGID: bustype 0x0019, vendor 0x484b,
//  product 0x1101, version 0x0100) reports RAW evdev codes with no xkb
//  keysym translation (gamepad buttons have layoutCode 0 / NoSymbol), so the
//  layout is identified by the raw code (pi::RawCode / ev.code) alone.  The
//  authoritative table of every on-board key and its device id lives in
//  initramfs/rg353mp_keys.h; this header only carries the GAME keys.
//
//  Mapping (confirmed against rg353mp_keys.h on the device):
//    D-Pad Left  (BTN_DPAD_LEFT,  546) -> move left
//    D-Pad Right (BTN_DPAD_RIGHT, 547) -> move right
//    D-Pad Down  (BTN_DPAD_DOWN,  545) -> soft drop
//    X           (BTN_X,          307) -> rotate clockwise
//    Y           (BTN_Y,          308) -> rotate counter-clockwise
//    B           (BTN_A,          304) -> hard drop
//    Start (BTN_START, 315)         -> pause
//    Select (BTN_SELECT, 314)       -> restart
//  The power button (KEY_POWER 116 on a separate evdev device, vendor 0) is
//  NOT a game key: the shell's keyboard handler catches it and requests the
//  platform stop (exit 0 -> init powers the device off).  Everything else
//  the gamepad emits is recognized in the enum below but left unassigned
//  (Key::None): D-Pad Up, A, L1/L2, R1/R2, the stick clicks (BTN_THUMBL/R),
//  F (BTN_MODE) and touch; the volume keys live on yet another device.
//
//  Compile-time selected by TETRIS_CONTROLLER_LAYOUT_RG353M_GAMEPAD (see
//  tetris/CMakeLists.txt CONTROLLER_LAYOUT); consumed by both the standalone
//  tetris main.cpp and the initramfs device shell.
// ============================================================================
#ifndef TETRIS_CONTROLLER_RG353M_H
#define TETRIS_CONTROLLER_RG353M_H

#include "tetris_backend.h"

#include <cstdint>

namespace tetris {

// Raw evdev codes of the on-board gamepad (initramfs/rg353mp_keys.h) -- the
// complete set the device emits; the ones without a game key below map to
// Key::None.
enum Rg353mRawCode : std::uint32_t {
    kRg353mSelect = 314,   // BTN_SELECT
    kRg353mStart  = 315,   // BTN_START
    kRg353mB      = 304,   // BTN_A     (the device's "B" button)
    kRg353mA      = 305,   // BTN_B     (the device's "A" button)
    kRg353mX      = 307,   // BTN_X     (the device's "X" button)
    kRg353mY      = 308,   // BTN_Y
    kRg353mL1     = 310,   // BTN_TL
    kRg353mR1     = 311,   // BTN_TR
    kRg353mL2     = 312,   // BTN_TL2
    kRg353mR2     = 313,   // BTN_TR2
    kRg353mF      = 316,   // BTN_MODE  (the device's "F" key)
    kRg353mLStick = 317,   // BTN_THUMBL (left stick click)
    kRg353mRStick = 318,   // BTN_THUMBR (right stick click)
    kRg353mUp     = 544,   // BTN_DPAD_UP
    kRg353mDown   = 545,   // BTN_DPAD_DOWN
    kRg353mLeft   = 546,   // BTN_DPAD_LEFT
    kRg353mRight  = 547,   // BTN_DPAD_RIGHT
};

// Maps one raw gamepad code to a game key; the recognized-but-unassigned
// codes (D-Pad Up / A / L-R / stick clicks / F) and everything foreign
// (touch, volume, power) yield Key::None, which callers ignore.
inline TetrisBackend::Key rg353mGamepadKey(std::uint32_t rawCode) {
    switch (rawCode) {
        case kRg353mLeft:  return TetrisBackend::Key::Left;
        case kRg353mRight: return TetrisBackend::Key::Right;
        case kRg353mDown:  return TetrisBackend::Key::Down;   // soft drop
        case kRg353mX:     return TetrisBackend::Key::RotateCW;
        case kRg353mY:     return TetrisBackend::Key::RotateCCW;
        case kRg353mB:     return TetrisBackend::Key::HardDrop;
        case kRg353mStart: return TetrisBackend::Key::Pause;
        case kRg353mSelect: return TetrisBackend::Key::Restart;
        default:           return TetrisBackend::Key::None;
    }
}

}  // namespace tetris

#endif  // TETRIS_CONTROLLER_RG353M_H