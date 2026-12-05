#pragma once

#include <string>

namespace Slic3r {
class DynamicPrintConfig;

namespace GUI {
// Apply the local bridge to a temporary print configuration only.
bool apply_kobra_cloud_print_host(DynamicPrintConfig& config);
std::string kobra_cloud_selected_printer();
void set_kobra_lan_print_target(bool active, std::string target);
}
}
