#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {

// Product data of commercial filaments, to fill in a new material from. Reads the format of Spoolman's
// external database, which the Open Filament Database (MIT licensed) publishes for the whole catalog.
class FilamentCatalog
{
public:
    static constexpr const char* URL = "https://api.openfilamentdatabase.org/spoolman/filaments.json";

    // Returns whether the text holds a catalog. Leaves the entries alone if it does not.
    bool parse(const std::string& text);
    bool empty() const { return m_entries.empty(); }

    // Entries that contain every word of the query, as fields of an inventory material.
    nlohmann::json search(const std::string& query, size_t limit) const;

private:
    struct Entry
    {
        std::string    text; // Lower case, what a query is matched with
        nlohmann::json material;
    };
    std::vector<Entry> m_entries;
};

} // namespace Slic3r
