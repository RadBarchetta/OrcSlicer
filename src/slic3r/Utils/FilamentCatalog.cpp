#include "FilamentCatalog.hpp"

#include <algorithm>
#include <cstddef>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <boost/algorithm/string/case_conv.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r {

namespace {

using json = nlohmann::json;

std::string text_of(const json& entry, const char* key)
{
    const auto it = entry.find(key);
    return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
}

void copy_number(const json& entry, const char* from, json& material, const char* to)
{
    const auto it = entry.find(from);
    if (it != entry.end() && it->is_number() && it->get<double>() > 0)
        material[to] = *it;
}

std::string color_of(const json& entry)
{
    std::string color = text_of(entry, "color_hex");
    if (color.empty()) {
        // A filament of several colors has a list instead.
        const auto colors = entry.find("color_hexes");
        if (colors != entry.end() && colors->is_array() && !colors->empty() && colors->front().is_string())
            color = colors->front().get<std::string>();
    }
    if (!color.empty() && color.front() == '#')
        color.erase(0, 1);
    color.resize(std::min<size_t>(color.size(), 6)); // Drops transparency
    return color.size() == 6 ? "#" + color : std::string();
}

} // namespace

bool FilamentCatalog::parse(const std::string& text)
{
    const json entries = json::parse(text, nullptr, false);
    if (!entries.is_array() || entries.empty())
        return false;
    std::vector<Entry> parsed;
    parsed.reserve(entries.size());
    for (const json& entry : entries) {
        if (!entry.is_object())
            continue;
        json material = {{"manufacturer", text_of(entry, "manufacturer")}, {"name", text_of(entry, "name")}, {"type", text_of(entry, "material")}};
        if (material["name"] == "")
            continue;
        if (std::string color = color_of(entry); !color.empty())
            material["color"] = std::move(color);
        copy_number(entry, "density", material, "density");
        copy_number(entry, "diameter", material, "diameter");
        copy_number(entry, "weight", material, "net_weight");
        copy_number(entry, "spool_weight", material, "spool_weight");
        copy_number(entry, "extruder_temp", material, "nozzle_temp");
        copy_number(entry, "bed_temp", material, "bed_temp");
        std::string words = material["manufacturer"].get<std::string>() + " " + material["name"].get<std::string>() + " " +
                            material["type"].get<std::string>() + " " + material.value("diameter", json(1.75)).dump();
        parsed.push_back({boost::algorithm::to_lower_copy(words), std::move(material)});
    }
    if (parsed.empty())
        return false;
    std::sort(parsed.begin(), parsed.end(), [](const Entry& a, const Entry& b) { return a.text < b.text; });
    m_entries = std::move(parsed);
    return true;
}

json FilamentCatalog::search(const std::string& query, size_t limit) const
{
    std::vector<std::string> words;
    std::istringstream       stream(boost::algorithm::to_lower_copy(query));
    for (std::string word; stream >> word;)
        words.push_back(word);

    json found = json::array();
    if (words.empty())
        return found;
    for (const Entry& entry : m_entries) {
        if (found.size() >= limit)
            break;
        if (std::all_of(words.begin(), words.end(), [&](const std::string& word) { return entry.text.find(word) != std::string::npos; }))
            found.push_back(entry.material);
    }
    return found;
}

} // namespace Slic3r
