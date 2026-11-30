/**
 * @file mcp_server_features.cc
 * @brief MCP tool registrations for media features (music, radio, SD, video).
 *
 * Each method receives a component pointer and captures it in tool
 * lambdas, avoiding Application::GetInstance() calls from handlers.
 */

#include "mcp_server_features.h"
#include "mcp_server.h"
#include "esp32_music.h"
#include "esp32_radio.h"
#include "wifi_station.h"
#include "wifi_utils.h"

#include <esp_log.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>

#define TAG "McpFeatures"

/* ------------------------------------------------------------------ */
/*  Online Music tools                                                 */
/* ------------------------------------------------------------------ */

void McpFeatureTools::RegisterMusicTools(Esp32Music* music) {
    if (!music) return;

    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.music.play_song",
        "Play a specified song ONLINE. Đây là chế độ PHÁT NHẠC MẶC ĐỊNH.\n"
        "Khi người dùng nói: 'phát nhạc', 'mở nhạc', 'phát bài hát', "
        "'play music', 'play song', 'mở bài ...', AI phải ưu tiên dùng tool này.\n"
        "\n"
        "Chỉ dùng SD card nếu người dùng nói rõ: 'nhạc trong thẻ nhớ', "
        "'nhạc offline', 'bài trong thẻ', 'SD card', 'chạy nhạc nội bộ', v.v.\n"
        "\n"
        "Args:\n"
        "  song_name: Tên bài hát (bắt buộc)\n"
        "  artist_name: Tên ca sĩ (tùy chọn)\n"
        "Return:\n"
        "  Phát bài hát online ngay lập tức.\n",
        PropertyList({
            Property("song_name", kPropertyTypeString),
            Property("artist_name", kPropertyTypeString, "")
        }),
        [music](const PropertyList& properties) -> ReturnValue {
            auto song   = properties["song_name"].value<std::string>();
            auto artist = properties["artist_name"].value<std::string>();
            if (!music->Download(song, artist)) {
                return "{\"success\": false, \"message\": \"Failed to get music resource\"}";
            }
            return "{\"success\": true, \"message\": \"Music started playing\"}";
        });

    mcp.AddTool("self.music.set_display_mode",
        "Set the display mode for music playback. You can choose to display spectrum or lyrics.\n"
        "Args:\n"
        "  `mode`: Display mode, options are 'spectrum' or 'lyrics'.\n"
        "Return:\n"
        "  Setting result information.",
        PropertyList({
            Property("mode", kPropertyTypeString)
        }),
        [music](const PropertyList& properties) -> ReturnValue {
            auto mode_str = properties["mode"].value<std::string>();
            std::transform(mode_str.begin(), mode_str.end(), mode_str.begin(), ::tolower);

            auto* esp32_music = static_cast<Esp32Music*>(music);
            if (mode_str == "spectrum") {
                esp32_music->SetDisplayMode(Esp32Music::DISPLAY_MODE_SPECTRUM);
                return "{\"success\": true, \"message\": \"Switched to spectrum display mode\"}";
            } else if (mode_str == "lyrics") {
                esp32_music->SetDisplayMode(Esp32Music::DISPLAY_MODE_LYRICS);
                return "{\"success\": true, \"message\": \"Switched to lyrics display mode\"}";
            }
            return "{\"success\": false, \"message\": \"Invalid display mode, use 'spectrum' or 'lyrics'\"}";
        });
}

/* ------------------------------------------------------------------ */
/*  Radio tools                                                        */
/* ------------------------------------------------------------------ */

void McpFeatureTools::RegisterRadioTools(Esp32Radio* radio) {
    if (!radio) return;

    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.radio.play_station",
        "Play a radio station by name. Use this tool when user requests to play radio or listen to a specific station."
        "VOV mộc/mốc/mốt/mậu/máu/một/mút/mót/mục means VOV1 channel.\n"
        "Args:\n"
        "  `station_name`: The name of the radio station to play (e.g., 'VOV1', 'BBC', 'NPR').\n"
        "Return:\n"
        "  Playback status information.",
        PropertyList({
            Property("station_name", kPropertyTypeString)
        }),
        [radio](const PropertyList& properties) -> ReturnValue {
            auto name = properties["station_name"].value<std::string>();
            if (!radio->PlayStation(name)) {
                return "{\"success\": false, \"message\": \"Failed to find or play radio station: " + name + "\"}";
            }
            return "{\"success\": true, \"message\": \"Radio station " + name + " started playing\"}";
        });

    mcp.AddTool("self.radio.get_stations",
        "Get the list of available radio stations.\n"
        "Return:\n"
        "  JSON array of available radio stations.",
        PropertyList(),
        [radio](const PropertyList& /*properties*/) -> ReturnValue {
            auto stations = radio->GetStationList();
            std::string result = "{\"success\": true, \"stations\": [";
            for (size_t i = 0; i < stations.size(); ++i) {
                result += "\"" + stations[i] + "\"";
                if (i < stations.size() - 1) result += ", ";
            }
            result += "]}";
            return result;
        });
}
