/**
 * @file free_music.cc
 * @brief Nguon nhac mien phi (Deezer public API) cho cau "phat mot bai nhac".
 *
 * Khong can API key, khong can dang ky, khong can server rieng. Device hoc
 * theo dung cach OTA/WebSocket van lam: HTTPS + cJSON.
 *
 * Vi sao khong dung archive.org / Audius / Jamendo:
 *   - archive.org va Audius deu tra **302 redirect** sang CDN khac, ma
 *     HttpClient cua esp-ml307 khong theo redirect -> "HTTP status 302".
 *   - Jamendo can client_id (dang ky), Deezer thi khong.
 *   - preview cua Deezer la MP3 128 kbps, host tra 200/206 truc tiep.
 * Gioi han: moi bai chi 30 giay (API mien phi). Bai day du = music_url.
 */

#include "free_music.h"

#include "board.h"

#include <esp_log.h>
#include <esp_random.h>
#include <cJSON.h>

#include <cstdio>
#include <cstring>

static const char* TAG = "FreeMusic";

namespace {

/* So ket qua lay ve moi lan tim: du de ngau nhien, van nho (moi ket qua
 * ~1.5 KB JSON) de khong ton internal RAM luc dang cho phat nhac. */
constexpr int kResultLimit = 5;

/* Chu de cho "phat nhac bat ki" - deu la tu khoa Deezer tra ket qua tot
 * (da thu 12/2026). ASCII de khoi phu thuoc bang ma. */
const char* const kAnyQueries[] = {
    "nhac viet hay nhat",
    "nhac tre viet nam",
    "nhac vang bat hu",
    "nhac bolero hay nhat",
    "nhac chill viet",
    "nhac tru tinh viet nam",
};
constexpr size_t kAnyQueryCount = sizeof(kAnyQueries) / sizeof(kAnyQueries[0]);

std::string UrlEncode(const std::string& str) {
    std::string out;
    char hex[4];
    for (unsigned char c : str) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';
        } else {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

std::string LowerAscii(const std::string& s) {
    std::string out = s;
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

/* Lay chuoi tu cJSON, tra ve false neu khong co/rong. */
bool JsonString(const cJSON* item, std::string& out) {
    if (!cJSON_IsString(item) || item->valuestring == nullptr || item->valuestring[0] == '\0') {
        return false;
    }
    out = item->valuestring;
    return true;
}

}  // namespace

namespace FreeMusic {

bool Search(const std::string& query, Track& out) {
    out = Track{};

    const std::string q = query.empty() ? std::string(kAnyQueries[0]) : query;
    const std::string url = "https://api.deezer.com/search?q=" + UrlEncode(q) +
                            "&limit=" + std::to_string(kResultLimit);
    ESP_LOGI(TAG, "Deezer search: '%s'", q.c_str());

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (!http) {
        ESP_LOGE(TAG, "CreateHttp failed");
        return false;
    }
    http->SetTimeout(15000);
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "application/json");

    if (!http->Open("GET", url)) {
        ESP_LOGE(TAG, "Khong ket noi duoc api.deezer.com");
        return false;
    }
    const int status = http->GetStatusCode();
    if (status != 200) {
        ESP_LOGE(TAG, "Deezer HTTP %d", status);
        http->Close();
        return false;
    }

    const std::string body = http->ReadAll();
    http->Close();
    ESP_LOGI(TAG, "Deezer response: %u byte", static_cast<unsigned>(body.size()));
    if (body.empty()) {
        return false;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        ESP_LOGE(TAG, "Deezer JSON parse failed");
        return false;
    }

    const cJSON* data = cJSON_GetObjectItem(root, "data");
    const int count = cJSON_IsArray(data) ? cJSON_GetArraySize(data) : 0;
    if (count <= 0) {
        ESP_LOGW(TAG, "Khong tim thay bai nao cho '%s'", q.c_str());
        cJSON_Delete(root);
        return false;
    }

    /* Chon ngau nhien trong N ket qua (bat dau tu mot vi tri ngau nhien roi
     * quet tiep) de moi lan goi khong ra dung mot bai. */
    const int start = static_cast<int>(esp_random() % static_cast<uint32_t>(count));
    bool found = false;
    for (int i = 0; i < count && !found; ++i) {
        const cJSON* item = cJSON_GetArrayItem(data, (start + i) % count);
        if (!cJSON_IsObject(item)) {
            continue;
        }
        Track t;
        if (!JsonString(cJSON_GetObjectItem(item, "preview"), t.url)) {
            continue;  // bai khong co preview (khong phat duoc)
        }
        JsonString(cJSON_GetObjectItem(item, "title"), t.title);
        JsonString(cJSON_GetObjectItem(item, "artist"), t.artist);
        if (t.artist.empty()) {
            const cJSON* artist = cJSON_GetObjectItem(item, "artist");
            if (cJSON_IsObject(artist)) {
                JsonString(cJSON_GetObjectItem(artist, "name"), t.artist);
            }
        }
        out = t;
        found = true;
    }

    cJSON_Delete(root);
    if (!found) {
        ESP_LOGW(TAG, "Khong co bai nao co preview");
        return false;
    }
    ESP_LOGI(TAG, "Chon: '%s - %s'", out.title.c_str(), out.artist.c_str());
    return true;
}

bool Random(Track& out) {
    const size_t index = static_cast<size_t>(esp_random() % kAnyQueryCount);
    return Search(kAnyQueries[index], out);
}

bool IsAnySongRequest(const std::string& text) {
    const std::string lower = LowerAscii(text);
    if (lower.empty()) {
        return true;
    }
    /* Cac cum tu ma server AI hay gui kem: "Nhac bat ky", "nhac", "music"... */
    static const char* const kPatterns[] = {
        "bat ky", "bat ki", "bat cu",
        "b\u1EA5t k",                    /* "bất k..." */
        "ngau nhien", "ng\u1EABu nhi\u00EAn",   /* "ngẫu nhiên" */
        "random", "any song", "tuy y", "t\u00F9y \u00FD",    /* "tùy ý" */
        "gi cung", "g\u00EC c\u0169ng",         /* "gì cũng" */
    };
    for (const char* pattern : kPatterns) {
        if (lower.find(pattern) != std::string::npos) {
            return true;
        }
    }
    /* Chi la ten the loai chung: "nhac" / "nhac viet" / "music". */
    return lower == "nhac" || lower == "music" || lower == "nhac viet" ||
           lower == "nh\u1EA1c vi\u1EC7t";
}

}  // namespace FreeMusic
