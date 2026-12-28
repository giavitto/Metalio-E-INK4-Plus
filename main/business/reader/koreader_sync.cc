#include "business/reader/koreader_sync.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <cJSON.h>
#include <esp_log.h>
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"

namespace {

constexpr const char* TAG = "KoReaderSync";

struct KoConfig {
    std::string server = "https://sync.koreader.rocks";
    std::string username;
    std::string password_md5;
    std::string device = "Metalio-E-INK-4-Plus";
    bool valid = false;
};

KoConfig LoadConfig() {
    KoConfig cfg{};
    SdAccessTransaction tx;
    if (!tx) {
        return cfg;
    }
    const std::string path = std::string(SD_APP_ROOT) + "/settings/koreader.json";
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return cfg;
    }
    std::string body;
    char buf[512];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && body.size() < 4096) {
        body.append(buf, n);
    }
    fclose(f);
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return cfg;
    }
    if (const auto* s = cJSON_GetObjectItemCaseSensitive(root.get(), "server"); cJSON_IsString(s) && s->valuestring && *s->valuestring) {
        cfg.server = s->valuestring;
        while (!cfg.server.empty() && cfg.server.back() == '/') {
            cfg.server.pop_back();
        }
    }
    if (const auto* u = cJSON_GetObjectItemCaseSensitive(root.get(), "username"); cJSON_IsString(u) && u->valuestring) {
        cfg.username = u->valuestring;
    }
    if (const auto* p = cJSON_GetObjectItemCaseSensitive(root.get(), "password_md5"); cJSON_IsString(p) && p->valuestring) {
        cfg.password_md5 = p->valuestring;
    }
    if (const auto* d = cJSON_GetObjectItemCaseSensitive(root.get(), "device"); cJSON_IsString(d) && d->valuestring && *d->valuestring) {
        cfg.device = d->valuestring;
    }
    cfg.valid = !cfg.username.empty() && !cfg.password_md5.empty();
    return cfg;
}

}  // namespace

KoReaderSyncResult KoReaderSync_Push(const std::string& doc_hash, const std::string& progress_xpath, float percentage) {
    KoReaderSyncResult res{};
    const auto cfg = LoadConfig();
    if (!cfg.valid) {
        res.error = "Configure settings/koreader.json";
        return res;
    }
    if (!Board::GetInstance().EnsureNetworkReady()) {
        res.error = "Wi-Fi not ready";
        return res;
    }
    auto net = Board::GetInstance().GetNetwork();
    auto http = net ? net->CreateHttp(0) : nullptr;
    if (!http) {
        res.error = "HTTP unavailable";
        return res;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> body(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddStringToObject(body.get(), "document", doc_hash.c_str());
    cJSON_AddStringToObject(body.get(), "progress", progress_xpath.c_str());
    cJSON_AddNumberToObject(body.get(), "percentage", percentage);
    cJSON_AddStringToObject(body.get(), "device", cfg.device.c_str());
    cJSON_AddStringToObject(body.get(), "device_id", cfg.device.c_str());
    std::unique_ptr<char, decltype(&cJSON_free)> json(cJSON_PrintUnformatted(body.get()), cJSON_free);
    if (!json) {
        res.error = "Out of memory";
        return res;
    }

    http->SetTimeout(15000);
    http->SetHeader("Accept", "application/vnd.koreader.v1+json");
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("x-auth-user", cfg.username);
    http->SetHeader("x-auth-key", cfg.password_md5);
    http->SetContent(std::string(json.get()));
    if (!http->Open("PUT", cfg.server + "/syncs/progress")) {
        res.error = "Connect failed";
        return res;
    }
    const int code = http->GetStatusCode();
    http->Close();
    if (code < 200 || code >= 300) {
        res.error = "HTTP " + std::to_string(code);
        return res;
    }
    res.ok = true;
    res.percentage = percentage;
    res.document = doc_hash;
    ESP_LOGI(TAG, "pushed progress doc=%s pct=%.3f", doc_hash.c_str(), percentage);
    return res;
}

KoReaderSyncResult KoReaderSync_Pull(const std::string& doc_hash) {
    KoReaderSyncResult res{};
    const auto cfg = LoadConfig();
    if (!cfg.valid) {
        res.error = "Configure settings/koreader.json";
        return res;
    }
    if (!Board::GetInstance().EnsureNetworkReady()) {
        res.error = "Wi-Fi not ready";
        return res;
    }
    auto net = Board::GetInstance().GetNetwork();
    auto http = net ? net->CreateHttp(0) : nullptr;
    if (!http) {
        res.error = "HTTP unavailable";
        return res;
    }
    http->SetTimeout(15000);
    http->SetHeader("Accept", "application/vnd.koreader.v1+json");
    http->SetHeader("x-auth-user", cfg.username);
    http->SetHeader("x-auth-key", cfg.password_md5);
    if (!http->Open("GET", cfg.server + "/syncs/progress/" + doc_hash)) {
        res.error = "Connect failed";
        return res;
    }
    const int code = http->GetStatusCode();
    std::string body;
    char buf[512];
    int n = 0;
    while ((n = http->Read(buf, sizeof(buf))) > 0 && body.size() < 4096) {
        body.append(buf, static_cast<size_t>(n));
    }
    http->Close();
    if (code < 200 || code >= 300) {
        res.error = "HTTP " + std::to_string(code);
        return res;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        res.error = "Bad JSON";
        return res;
    }
    if (const auto* pct = cJSON_GetObjectItemCaseSensitive(root.get(), "percentage"); cJSON_IsNumber(pct)) {
        res.percentage = static_cast<float>(pct->valuedouble);
        res.ok = true;
        res.document = doc_hash;
    } else {
        res.error = "No remote progress";
    }
    return res;
}
