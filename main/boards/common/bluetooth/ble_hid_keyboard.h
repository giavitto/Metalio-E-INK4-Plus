#pragma once

#include <cstddef>
#include <cstdint>

enum class BleHidKeyType : uint8_t {
    Char = 0,
    Backspace,
    Enter,
    Tab,
    Escape,
    Delete,
    ArrowLeft,
    ArrowRight,
    ArrowUp,
    ArrowDown,
};

struct BleHidKeyEvent {
    BleHidKeyType type = BleHidKeyType::Char;
    char ch = 0;         // Valid when type == Char (ASCII printable)
    uint8_t mods = 0;    // HID modifier byte (bit0=LCtrl, bit1=LShift, bit2=LAlt, bit3=LGui, ...)
};

using BleHidKeyCallback = void (*)(const BleHidKeyEvent& ev, void* user_data);

/** @brief Feed a raw BLE HID keyboard input report (8-byte boot format or 9-byte w/ report ID). */
void BleHidKeyboard_ProcessReport(const uint8_t* data, size_t len);

/** @brief Reset active held-key state (call on BLE disconnect). */
void BleHidKeyboard_Reset();

/** @brief Register the active foreground keyboard listener (nullptr to detach). */
void BleHidKeyboard_SetListener(BleHidKeyCallback cb, void* user_data);
