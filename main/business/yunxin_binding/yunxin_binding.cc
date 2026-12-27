#include "yunxin_binding.h"

// Yunxin cloud binding disabled in clean local build.
bool YunxinBinding::Enabled() {
    return false;
}

bool YunxinBinding::NeedsBinding() {
    return false;
}

bool YunxinBinding::HasBindingQr() {
    return false;
}

bool YunxinBinding::IsDue() {
    return false;
}

esp_err_t YunxinBinding::Check(bool& active) {
    active = false;
    return ESP_ERR_NOT_SUPPORTED;
}

bool YunxinBinding::ReadChanges(Snapshot& snapshot) {
    snapshot = {};
    return false;
}
