#pragma once

#include <string>

namespace Slic3r {
class DynamicPrintConfig;

namespace GUI {
// Apply the local bridge to a temporary print configuration only.
bool apply_kobra_cloud_print_host(DynamicPrintConfig& config);
std::string kobra_cloud_selected_printer();
// Whether the edited printer preset is a Kobra S1 Max, the printer the bundled Anycubic plugin serves.
bool kobra_s1_max_preset_selected();
// Sends a Device page message to the Anycubic plugin. Returns false when the plugin is not active.
bool send_kobra_plugin_message(const std::string& message);
// Sends a message to the Device page of the Anycubic plugin, if it is open.
void post_to_kobra_page(const std::string& message);
void set_kobra_lan_print_target(bool active, std::string target);
}
}
