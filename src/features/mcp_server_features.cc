/**
 * @file mcp_server_features.cc
 * @brief MCP tool registrations for media features (radio, SD, video).
 *
 * Each method receives a component pointer and captures it in tool
 * lambdas, avoiding Application::GetInstance() calls from handlers.
 */

#include "mcp_server_features.h"
#include "mcp_server.h"
#include "esp32_radio.h"
#include "wifi_station.h"
#include "wifi_utils.h"

#include <esp_log.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>

#define TAG "McpFeatures"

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
