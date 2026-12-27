#include "boards/common/bluetooth/ble_hid_keyboard.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace {

std::mutex s_mutex;
BleHidKeyCallback s_callback = nullptr;
void* s_user_data = nullptr;
uint8_t s_prev_keys[6] = {};

// USB HID Keyboard/Keypad usage page (0x07) -> US-QWERTY ASCII table.
char DecodeUsage(uint8_t usage, bool shift) {
    if (usage >= 0x04 && usage <= 0x1D) {
        const char base = static_cast<char>('a' + (usage - 0x04));
        return shift ? static_cast<char>(base - 'a' + 'A') : base;
    }
    if (usage >= 0x1E && usage <= 0x26) {
        static const char kNoShift[] = "123456789";
        static const char kShift[] = "!@#$%^&*(";
        return shift ? kShift[usage - 0x1E] : kNoShift[usage - 0x1E];
    }
    switch (usage) {
        case 0x27: return shift ? ')' : '0';
        case 0x2C: return ' ';
        case 0x2D: return shift ? '_' : '-';
        case 0x2E: return shift ? '+' : '=';
        case 0x2F: return shift ? '{' : '[';
        case 0x30: return shift ? '}' : ']';
        case 0x31: return shift ? '|' : '\\';
        case 0x33: return shift ? ':' : ';';
        case 0x34: return shift ? '"' : '\'';
        case 0x35: return shift ? '~' : '`';
        case 0x36: return shift ? '<' : ',';
        case 0x37: return shift ? '>' : '.';
        case 0x38: return shift ? '?' : '/';
        default: return 0;
    }
}

void Emit(const BleHidKeyEvent& ev) {
    BleHidKeyCallback cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        cb = s_callback;
        ud = s_user_data;
    }
    if (cb) {
        cb(ev, ud);
    }
}

}  // namespace

void BleHidKeyboard_ProcessReport(const uint8_t* data, size_t len) {
    if (!data || len < 3) {
        return;
    }
    // Standard 8-byte boot keyboard report: [mods, reserved, k0..k5].
    // Some BLE keyboards send 9 bytes with report ID prefixed; skip it if present.
    const uint8_t* report = data;
    size_t rlen = len;
    if (len == 9) {
        report = data + 1;
        rlen = 8;
    }
    const uint8_t mods = report[0];
    const bool shift = (mods & 0x22u) != 0;  // Left or Right Shift
    const size_t key_offset = rlen >= 8 ? 2 : 1;
    uint8_t cur_keys[6] = {};
    const size_t count = std::min<size_t>(6, rlen > key_offset ? rlen - key_offset : 0);
    for (size_t i = 0; i < count; ++i) {
        cur_keys[i] = report[key_offset + i];
    }

    for (size_t i = 0; i < count; ++i) {
        const uint8_t usage = cur_keys[i];
        if (usage == 0 || usage == 1) {
            continue;
        }
        bool was_down = false;
        for (uint8_t prev : s_prev_keys) {
            if (prev == usage) {
                was_down = true;
                break;
            }
        }
        if (was_down) {
            continue;
        }
        BleHidKeyEvent ev{};
        ev.mods = mods;
        switch (usage) {
            case 0x28: ev.type = BleHidKeyType::Enter; Emit(ev); break;
            case 0x29: ev.type = BleHidKeyType::Escape; Emit(ev); break;
            case 0x2A: ev.type = BleHidKeyType::Backspace; Emit(ev); break;
            case 0x2B: ev.type = BleHidKeyType::Tab; Emit(ev); break;
            case 0x4C: ev.type = BleHidKeyType::Delete; Emit(ev); break;
            case 0x4F: ev.type = BleHidKeyType::ArrowRight; Emit(ev); break;
            case 0x50: ev.type = BleHidKeyType::ArrowLeft; Emit(ev); break;
            case 0x51: ev.type = BleHidKeyType::ArrowDown; Emit(ev); break;
            case 0x52: ev.type = BleHidKeyType::ArrowUp; Emit(ev); break;
            default: {
                const char ch = DecodeUsage(usage, shift);
                if (ch != 0) {
                    ev.type = BleHidKeyType::Char;
                    ev.ch = ch;
                    Emit(ev);
                }
                break;
            }
        }
    }
    std::memcpy(s_prev_keys, cur_keys, sizeof(s_prev_keys));
}

void BleHidKeyboard_Reset() {
    std::memset(s_prev_keys, 0, sizeof(s_prev_keys));
}

void BleHidKeyboard_SetListener(BleHidKeyCallback cb, void* user_data) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_callback = cb;
    s_user_data = user_data;
}
