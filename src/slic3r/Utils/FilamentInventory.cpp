#include "FilamentInventory.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <ios>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/system/error_code.hpp>
#include <nlohmann/json.hpp>

#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"

namespace Slic3r {

namespace {

using json = nlohmann::json;

constexpr int    FILE_VERSION = 1;
constexpr size_t MAX_HISTORY  = 1000;
constexpr double MAX_WEIGHT   = 100000; // g
// Progress moves in small steps. Saving the file for each of them would be wasteful.
constexpr double MIN_CHARGE = 0.05; // g
// A printer needs a while to download and start a job, and reports none, or the previous one, until then.
constexpr std::int64_t START_TIMEOUT = 600; // s
// A print that ended longer than this after its last report may have run on unseen.
constexpr std::int64_t MAX_REPORT_GAP = 120; // s
// For how long a job that is reported again can be the one that seemed to be over, rather than a repeat.
constexpr std::int64_t MAX_RESUME_GAP = 3600; // s
// Reports are seconds apart, so the last one before the end of a print shows a little less than 100%.
constexpr double FINISHED_FRACTION = 0.97;

// Whether two job keys, "<source>:<name>", name different jobs. Sources such as LAN and cloud name the same job
// differently, so keys of two sources can't tell.
bool different_jobs(const std::string& a, const std::string& b)
{
    return !a.empty() && !b.empty() && a != b && a.substr(0, a.find(':')) == b.substr(0, b.find(':'));
}

// Compares file names without their folder and extension, since a printer may report them differently.
bool same_file(const std::string& a, const std::string& b)
{
    const auto plain = [](const std::string& path) {
        std::string name = path.substr(path.find_last_of("/\\") + 1);
        for (const char* extension : {".3mf", ".gcode"})
            if (boost::algorithm::iends_with(name, extension))
                name.resize(name.size() - std::string_view(extension).size());
        return boost::algorithm::to_lower_copy(name);
    };
    return !a.empty() && !b.empty() && plain(a) == plain(b);
}

template<class T> T value_or(const json& object, const char* key, T fallback)
{
    const auto it = object.find(key);
    if (it == object.end())
        return fallback;
    try {
        return it->get<T>();
    } catch (const json::exception&) {
        return fallback;
    }
}

std::string trimmed(const json& object, const char* key)
{
    const std::string text  = value_or<std::string>(object, key, "");
    const auto        first = text.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

bool valid_color(const std::string& color)
{
    return color.size() == 7 && color[0] == '#' && color.find_first_not_of("0123456789abcdefABCDEF", 1) == std::string::npos;
}

bool in_range(double value, double low, double high) { return std::isfinite(value) && value >= low && value <= high; }

const json& array_or_empty(const json& object, const char* key)
{
    static const json empty = json::array();
    const auto        it    = object.find(key);
    return it != object.end() && it->is_array() ? *it : empty;
}

const json& object_or_empty(const json& object, const char* key)
{
    static const json empty = json::object();
    const auto        it    = object.find(key);
    return it != object.end() && it->is_object() ? *it : empty;
}

json to_json(const FilamentMaterial& m)
{
    return {{"id", m.id}, {"manufacturer", m.manufacturer}, {"name", m.name}, {"type", m.type}, {"color", m.color},
            {"preset", m.preset}, {"ace_type", m.ace_type}, {"notes", m.notes}, {"diameter", m.diameter}, {"density", m.density},
            {"net_weight", m.net_weight}, {"spool_weight", m.spool_weight}, {"price", m.price},
            {"nozzle_temp", m.nozzle_temp}, {"bed_temp", m.bed_temp}};
}

FilamentMaterial material_from(const json& j)
{
    FilamentMaterial m;
    m.id           = value_or(j, "id", 0);
    m.manufacturer = trimmed(j, "manufacturer");
    m.name         = trimmed(j, "name");
    m.type         = trimmed(j, "type");
    m.color        = value_or(j, "color", m.color);
    m.preset       = value_or(j, "preset", m.preset);
    m.ace_type     = trimmed(j, "ace_type");
    m.notes        = value_or(j, "notes", m.notes);
    m.diameter     = value_or(j, "diameter", m.diameter);
    m.density      = value_or(j, "density", m.density);
    m.net_weight   = value_or(j, "net_weight", m.net_weight);
    m.spool_weight = value_or(j, "spool_weight", m.spool_weight);
    m.price        = value_or(j, "price", m.price);
    m.nozzle_temp  = value_or(j, "nozzle_temp", m.nozzle_temp);
    m.bed_temp     = value_or(j, "bed_temp", m.bed_temp);
    return m;
}

json to_json(const FilamentSpool& s)
{
    return {{"id", s.id}, {"material", s.material_id}, {"number", s.number}, {"initial", s.initial}, {"remaining", s.remaining},
            {"location", s.location}, {"lot", s.lot}, {"purchased", s.purchased}, {"notes", s.notes}, {"archived", s.archived},
            {"spool_weight", s.spool_weight}};
}

// Fields that `j` leaves out keep their value in `s`.
FilamentSpool spool_from(const json& j, FilamentSpool s = {})
{
    s.id          = value_or(j, "id", s.id);
    s.material_id = value_or(j, "material", s.material_id);
    s.initial     = value_or(j, "initial", s.initial);
    s.remaining   = value_or(j, "remaining", s.remaining);
    s.location    = j.contains("location") ? trimmed(j, "location") : s.location;
    s.lot         = j.contains("lot") ? trimmed(j, "lot") : s.lot;
    s.purchased   = value_or(j, "purchased", s.purchased);
    s.notes       = value_or(j, "notes", s.notes);
    s.archived    = value_or(j, "archived", s.archived);
    s.spool_weight = value_or(j, "spool_weight", s.spool_weight);
    return s;
}

json to_json(const std::vector<UsageLine>& lines)
{
    json result = json::array();
    for (const UsageLine& line : lines)
        result.push_back({{"slot", line.slot}, {"spool", line.spool_id}, {"spool_name", line.spool_name}, {"grams", line.grams},
                          {"meters", line.meters}});
    return result;
}

std::vector<UsageLine> lines_from(const json& array)
{
    std::vector<UsageLine> lines;
    for (const json& j : array)
        lines.push_back({value_or<std::string>(j, "slot", ""), value_or(j, "spool", 0), value_or<std::string>(j, "spool_name", ""),
                         value_or(j, "grams", 0.), value_or(j, "meters", 0.)});
    return lines;
}

json to_json(const TrackedPrint& p)
{
    json plan = json::array();
    for (const PlannedFilament& filament : p.plan)
        plan.push_back({{"slot", filament.slot}, {"grams", filament.grams}, {"meters", filament.meters}});
    return {{"file", p.file}, {"key", p.key}, {"started", p.started}, {"last_seen", p.last_seen}, {"fraction", p.fraction},
            {"reported", p.reported}, {"length", p.length}, {"counted", p.counted}, {"idle_seen", p.idle_seen},
            {"loaded_slot", p.loaded_slot}, {"plan", std::move(plan)}, {"lines", to_json(p.lines)}};
}

TrackedPrint print_from(const json& j)
{
    TrackedPrint p;
    p.file       = value_or(j, "file", p.file);
    p.key        = value_or(j, "key", p.key);
    p.started    = value_or(j, "started", p.started);
    p.last_seen  = value_or(j, "last_seen", p.last_seen);
    p.fraction   = value_or(j, "fraction", p.fraction);
    p.reported   = value_or(j, "reported", p.fraction);
    p.length     = value_or(j, "length", p.length);
    p.counted    = value_or(j, "counted", p.counted);
    p.idle_seen  = value_or(j, "idle_seen", p.idle_seen);
    p.loaded_slot = value_or(j, "loaded_slot", p.loaded_slot);
    for (const json& filament : array_or_empty(j, "plan"))
        p.plan.push_back({value_or<std::string>(filament, "slot", ""), value_or(filament, "grams", 0.), value_or(filament, "meters", 0.)});
    p.lines = lines_from(array_or_empty(j, "lines"));
    return p;
}

json to_json(const std::vector<PrinterSlot>& slots)
{
    json result = json::array();
    for (const PrinterSlot& slot : slots)
        result.push_back({{"id", slot.id}, {"label", slot.label}, {"type", slot.type}, {"color", slot.color}});
    return result;
}

std::pair<std::int64_t, std::uint64_t> file_stamp(const std::string& path)
{
    boost::system::error_code time_error, size_error;
    const auto                time = boost::filesystem::last_write_time(path, time_error);
    const auto                size = boost::filesystem::file_size(path, size_error);
    if (time_error || size_error)
        return {0, 0};
    return {static_cast<std::int64_t>(time), static_cast<std::uint64_t>(size)};
}

} // namespace

// What a printer says is in a slot, to notice when that changes. Empty when it reports no filament.
static std::string reported_filament(const PrinterSlot& slot) { return slot.type.empty() ? std::string() : slot.type + " " + slot.color; }

json to_json(const FilamentProfile& profile)
{
    return {{"type", profile.type}, {"density", profile.density}, {"diameter", profile.diameter}, {"nozzle_low", profile.nozzle_low},
            {"nozzle_high", profile.nozzle_high}, {"bed_low", profile.bed_low}, {"bed_high", profile.bed_high}};
}

FilamentInventory::FilamentInventory(std::string path, ProfileLookup profiles) : m_path(std::move(path)), m_profiles(std::move(profiles))
{
    load();
}

void FilamentInventory::load()
{
    m_file_stamp = file_stamp(m_path);
    if (m_file_stamp == std::pair<std::int64_t, std::uint64_t>{0, 0})
        return;
    json loaded;
    {
        boost::nowide::ifstream file(m_path);
        loaded = json::parse(file, nullptr, false);
    }
    if (loaded.is_object()) {
        parse(loaded);
        return;
    }
    // Never write over a supply that cannot be read: it may be recoverable by hand.
    const std::string         backup = m_path + ".damaged";
    boost::system::error_code error;
    boost::filesystem::copy_file(m_path, backup, boost::filesystem::copy_options::overwrite_existing, error);
    BOOST_LOG_TRIVIAL(error) << "The filament inventory " << m_path << " is not readable, kept a copy: " << !error;
    m_file_error = "The saved filament supply could not be read. A copy was kept in " + backup + ".";
}

bool FilamentInventory::reload_if_changed()
{
    const auto stamp = file_stamp(m_path);
    if (stamp == m_file_stamp || stamp.second == 0)
        return false;
    load();
    return true;
}

void FilamentInventory::parse(const json& data)
{
    m_materials.clear();
    m_spools.clear();
    m_printers.clear();
    m_prints.clear();
    m_ended.clear();
    m_history.clear();
    m_next_id = value_or(data, "next_id", 1);

    for (const json& j : array_or_empty(data, "materials")) {
        m_materials.push_back(material_from(j));
        m_next_id = std::max(m_next_id, m_materials.back().id + 1);
    }
    for (const json& j : array_or_empty(data, "spools")) {
        m_spools.push_back(spool_from(j));
        m_spools.back().number = value_or(j, "number", 0);
        m_next_id = std::max(m_next_id, m_spools.back().id + 1);
    }
    for (FilamentSpool& spool : m_spools)
        if (spool.number < 1)
            spool.number = free_number(spool.material_id);
    for (const auto& [key, j] : object_or_empty(data, "printers").items()) {
        InventoryPrinter printer;
        printer.name = value_or<std::string>(j, "name", key);
        for (const json& slot : array_or_empty(j, "slots"))
            printer.slots.push_back({value_or<std::string>(slot, "id", ""), value_or<std::string>(slot, "label", ""),
                                     value_or<std::string>(slot, "type", ""), value_or<std::string>(slot, "color", "")});
        for (const auto& [slot, spool] : object_or_empty(j, "spools").items())
            if (spool.is_number_integer() && find_spool(spool.get<int>()))
                printer.spools[slot] = spool.get<int>();
        for (const auto& [slot, reported] : object_or_empty(j, "empty").items())
            if (reported.is_string())
                printer.empty[slot] = reported.get<std::string>();
        m_printers[key] = std::move(printer);
    }
    for (const auto& [key, j] : object_or_empty(data, "prints").items())
        m_prints[key] = print_from(j);
    for (const auto& [key, j] : object_or_empty(data, "ended").items())
        m_ended[key] = {print_from(object_or_empty(j, "print")), value_or<std::int64_t>(j, "time", 0), value_or(j, "entry", 0)};
    for (const json& j : array_or_empty(data, "history")) {
        UsageEntry entry;
        entry.id        = value_or(j, "id", 0);
        entry.time      = value_or<std::int64_t>(j, "time", 0);
        entry.printer   = value_or<std::string>(j, "printer", "");
        entry.file      = value_or<std::string>(j, "file", "");
        entry.result    = value_or<std::string>(j, "result", "");
        entry.estimated = value_or(j, "estimated", false);
        entry.lines     = lines_from(array_or_empty(j, "lines"));
        m_next_id       = std::max(m_next_id, entry.id + 1);
        m_history.push_back(std::move(entry));
    }
    // Files of 1.3.0 test builds don't have the last prints, but the history, newest first, tells them.
    if (!data.contains("ended"))
        for (const UsageEntry& entry : m_history)
            if (!entry.printer.empty()) {
                EndedPrint last;
                last.print.file     = entry.file;
                last.print.fraction = last.print.reported = 1;
                for (const UsageLine& line : entry.lines)
                    last.print.length += line.meters * 1000;
                last.time  = entry.time;
                last.entry = -1;
                m_ended.emplace(entry.printer, std::move(last));
            }
}

json FilamentInventory::data() const
{
    json materials = json::array(), spools = json::array(), printers = json::object(), prints = json::object(), ended = json::object(),
         history = json::array();
    for (const FilamentMaterial& material : m_materials)
        materials.push_back(to_json(material));
    for (const FilamentSpool& spool : m_spools)
        spools.push_back(to_json(spool));
    for (const auto& [key, printer] : m_printers)
        printers[key] = {{"name", printer.name}, {"slots", to_json(printer.slots)}, {"spools", json(printer.spools)},
                         {"empty", json(printer.empty)}};
    for (const auto& [key, print] : m_prints)
        prints[key] = to_json(print);
    for (const auto& [key, last] : m_ended)
        ended[key] = {{"print", to_json(last.print)}, {"time", last.time}, {"entry", last.entry}};
    for (const UsageEntry& entry : m_history)
        history.push_back({{"id", entry.id}, {"time", entry.time}, {"printer", entry.printer}, {"file", entry.file},
                           {"result", entry.result}, {"estimated", entry.estimated}, {"lines", to_json(entry.lines)}});
    return {{"version", FILE_VERSION}, {"next_id", m_next_id}, {"materials", std::move(materials)}, {"spools", std::move(spools)},
            {"printers", std::move(printers)}, {"prints", std::move(prints)}, {"ended", std::move(ended)}, {"history", std::move(history)}};
}

json FilamentInventory::state() const
{
    json result     = data();
    result["error"] = m_file_error;
    return result;
}

void FilamentInventory::save()
{
    const std::string temporary = m_path + ".tmp";
    bool              written   = false;
    try {
        boost::nowide::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << data().dump(1, ' ', false, json::error_handler_t::replace);
        file.close();
        written = file.good();
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "Writing the filament inventory failed: " << error.what();
    }
    if (written) {
        const std::error_code error = rename_file(temporary, m_path);
        written                     = !error;
        if (error)
            BOOST_LOG_TRIVIAL(error) << "Replacing the filament inventory failed: " << error.message();
    }
    m_file_error = written ? std::string() : "The last change could not be saved to " + m_path + ".";
    if (written)
        m_file_stamp = file_stamp(m_path);
}

FilamentMaterial* FilamentInventory::find_material(int id)
{
    const auto it = std::find_if(m_materials.begin(), m_materials.end(), [id](const auto& material) { return material.id == id; });
    return it == m_materials.end() ? nullptr : &*it;
}

FilamentSpool* FilamentInventory::find_spool(int id)
{
    const auto it = std::find_if(m_spools.begin(), m_spools.end(), [id](const auto& spool) { return spool.id == id; });
    return it == m_spools.end() ? nullptr : &*it;
}

int FilamentInventory::free_number(int material_id) const
{
    int number = 1;
    while (std::any_of(m_spools.begin(), m_spools.end(),
                       [&](const auto& spool) { return spool.material_id == material_id && spool.number == number; }))
        ++number;
    return number;
}

double FilamentInventory::empty_spool_weight(const FilamentSpool& spool) const
{
    const FilamentMaterial* known = material(spool.material_id);
    return spool.spool_weight >= 0 || !known ? std::max(0., spool.spool_weight) : known->spool_weight;
}

std::string FilamentInventory::spool_name(int id) const
{
    for (const FilamentSpool& spool : m_spools)
        if (spool.id == id)
            for (const FilamentMaterial& material : m_materials)
                if (material.id == spool.material_id) {
                    const std::string gap = material.manufacturer.empty() || material.name.empty() ? "" : " ";
                    // The number only matters next to other spools of the same material.
                    const bool several = std::count_if(m_spools.begin(), m_spools.end(), [&](const auto& other) {
                                             return other.material_id == material.id && (!other.archived || other.id == id);
                                         }) > 1;
                    return material.manufacturer + gap + material.name + (several ? " #" + std::to_string(spool.number) : "");
                }
    return {};
}

int FilamentInventory::spool_in_slot(const std::string& printer, const std::string& slot) const
{
    const auto it = m_printers.find(printer);
    if (it == m_printers.end())
        return 0;
    const auto spool = it->second.spools.find(slot);
    return spool == it->second.spools.end() ? 0 : spool->second;
}

const FilamentMaterial* FilamentInventory::material_in_slot(const std::string& printer, const std::string& slot) const
{
    const int id = spool_in_slot(printer, slot);
    for (const FilamentSpool& spool : m_spools)
        if (id != 0 && spool.id == id)
            return material(spool.material_id);
    return nullptr;
}

double FilamentInventory::grams_per_meter(const std::string& printer, const std::string& slot) const
{
    if (const auto print = m_prints.find(printer); print != m_prints.end())
        for (const PlannedFilament& planned : print->second.plan)
            if (planned.slot == slot && planned.meters > 0)
                return planned.grams / planned.meters;

    const FilamentMaterial  usual;
    const FilamentMaterial* assigned = material_in_slot(printer, slot);
    const FilamentMaterial& material = assigned ? *assigned : usual;
    double                  diameter = material.diameter;
    double                  density  = material.density;
    if (m_profiles && !material.preset.empty())
        if (const auto profile = m_profiles(material.preset)) {
            diameter = profile->diameter > 0 ? profile->diameter : diameter;
            density  = profile->density > 0 ? profile->density : density;
        }
    return PI * diameter * diameter / 4 * density;
}

const FilamentMaterial* FilamentInventory::material(int id) const
{
    const auto it = std::find_if(m_materials.begin(), m_materials.end(), [id](const auto& candidate) { return candidate.id == id; });
    return it == m_materials.end() ? nullptr : &*it;
}

bool FilamentInventory::is_set_empty(const std::string& printer, const std::string& slot) const
{
    const auto it = m_printers.find(printer);
    return it != m_printers.end() && it->second.empty.count(slot) != 0;
}

bool FilamentInventory::clear_set_empty(const std::string& printer, const std::string& slot)
{
    if (!is_set_empty(printer, slot))
        return false;
    reload_if_changed();
    m_printers[printer].empty.erase(slot);
    save();
    return true;
}

const InventoryPrinter* FilamentInventory::printer(const std::string& key) const
{
    const auto it = m_printers.find(key);
    return it == m_printers.end() ? nullptr : &it->second;
}

void FilamentInventory::unassign(int spool_id)
{
    for (auto& [key, printer] : m_printers)
        for (auto it = printer.spools.begin(); it != printer.spools.end();)
            it = it->second == spool_id ? printer.spools.erase(it) : std::next(it);
}

std::string FilamentInventory::apply(const json& command, std::int64_t now)
{
    if (!command.is_object())
        return "Unknown command.";
    reload_if_changed();
    const std::string name = value_or<std::string>(command, "command", "");
    std::string       problem;
    if (name == "save_material") {
        problem = save_material(command);
    } else if (name == "delete_material") {
        const int id = value_or(command, "id", 0);
        if (std::any_of(m_spools.begin(), m_spools.end(), [id](const auto& spool) { return spool.material_id == id; }))
            return "Delete the spools of this material first.";
        m_materials.erase(std::remove_if(m_materials.begin(), m_materials.end(), [id](const auto& material) { return material.id == id; }),
                          m_materials.end());
    } else if (name == "save_spool") {
        problem = save_spools(command);
    } else if (name == "delete_spool") {
        const int id = value_or(command, "id", 0);
        unassign(id);
        m_spools.erase(std::remove_if(m_spools.begin(), m_spools.end(), [id](const auto& spool) { return spool.id == id; }), m_spools.end());
    } else if (name == "set_remaining") {
        problem = set_remaining(command);
    } else if (name == "assign") {
        problem = assign(command);
    } else if (name == "record_usage") {
        problem = record_usage(command, now);
    } else if (name == "edit_usage") {
        problem = edit_usage(command);
    } else if (name == "delete_usage") {
        problem = delete_usage(command);
    } else if (name == "forget_printer") {
        const std::string printer = value_or<std::string>(command, "printer", "");
        if (has_active_print(printer))
            return "This printer has a print that is being counted.";
        m_printers.erase(printer);
        m_ended.erase(printer);
    } else {
        return "Unknown command.";
    }
    if (problem.empty()) {
        save();
        problem = m_file_error;
    }
    return problem;
}

std::string FilamentInventory::save_material(const json& fields)
{
    FilamentMaterial material = material_from(fields);
    if (material.name.empty() && material.manufacturer.empty())
        return "Enter a name or a manufacturer.";
    if (material.type.empty())
        return "Enter a material type, such as PLA.";
    if (!valid_color(material.color))
        return "Choose a color.";
    if (!in_range(material.diameter, 0.5, 5))
        return "Enter a diameter between 0.5 and 5 mm.";
    if (!in_range(material.density, 0.1, 20))
        return "Enter a density between 0.1 and 20 g/cm³.";
    if (!in_range(material.net_weight, 1, MAX_WEIGHT))
        return "Enter how many grams of filament a new spool holds.";
    if (!in_range(material.spool_weight, 0, MAX_WEIGHT))
        return "The empty spool weight can't be negative.";
    if (!in_range(material.price, 0, 1e6))
        return "The price can't be negative.";
    if (!in_range(material.nozzle_temp, 0, 500) || !in_range(material.bed_temp, 0, 200))
        return "Enter the temperatures in °C.";
    if (material.id == 0) {
        material.id = m_next_id++;
        m_materials.push_back(std::move(material));
        return {};
    }
    FilamentMaterial* existing = find_material(material.id);
    if (!existing)
        return "This material no longer exists.";
    *existing = std::move(material);
    return {};
}

std::string FilamentInventory::save_spools(const json& fields)
{
    const int      id       = value_or(fields, "id", 0);
    FilamentSpool* existing = find_spool(id);
    if (id != 0 && !existing)
        return "This spool no longer exists.";
    FilamentSpool spool = spool_from(fields, existing ? *existing : FilamentSpool());
    if (!find_material(spool.material_id))
        return "Choose a material for the spool.";
    if (!in_range(spool.initial, 1, MAX_WEIGHT))
        return "Enter how many grams of filament the spool held when it was new.";
    // A negative value is left alone unless the user changes it.
    if (!in_range(spool.remaining, existing ? std::min(0., existing->remaining) : 0, MAX_WEIGHT))
        return "Enter how many grams of filament are left.";
    if (spool.spool_weight > MAX_WEIGHT)
        return "Enter the weight of the empty spool.";
    if (existing) {
        if (spool.material_id != existing->material_id)
            spool.number = free_number(spool.material_id);
        *existing = spool;
        if (spool.archived)
            unassign(spool.id);
        return {};
    }
    const int count = value_or(fields, "count", 1);
    if (count < 1 || count > 100)
        return "Add between 1 and 100 spools at a time.";
    for (int i = 0; i < count; ++i) {
        spool.id     = m_next_id++;
        spool.number = free_number(spool.material_id);
        m_spools.push_back(spool);
    }
    return {};
}

std::string FilamentInventory::set_remaining(const json& command)
{
    FilamentSpool* spool = find_spool(value_or(command, "spool", 0));
    if (!spool)
        return "This spool no longer exists.";
    double remaining = value_or(command, "remaining", -1.);
    if (command.contains("gross")) {
        const double empty = value_or(command, "spool_weight", empty_spool_weight(*spool));
        if (!in_range(empty, 0, MAX_WEIGHT))
            return "Enter the weight of the empty spool.";
        remaining = value_or(command, "gross", -1.) - empty;
        if (remaining < 0)
            return "That is less than the empty spool weighs.";
    }
    if (!in_range(remaining, 0, MAX_WEIGHT))
        return "Enter how many grams of filament are left.";
    spool->remaining = remaining;
    // One that weighs what the material says keeps following the material.
    if (command.contains("spool_weight") && value_or(command, "spool_weight", -1.) != empty_spool_weight(*spool))
        spool->spool_weight = value_or(command, "spool_weight", -1.);
    return {};
}

std::string FilamentInventory::assign(const json& command)
{
    const std::string key     = value_or<std::string>(command, "printer", "");
    const std::string slot    = value_or<std::string>(command, "slot", "");
    const int         id      = value_or(command, "spool", 0);
    const auto        printer = m_printers.find(key);
    if (printer == m_printers.end() || slot.empty())
        return "This printer slot no longer exists.";
    if (id == 0) {
        printer->second.spools.erase(slot);
        if (value_or(command, "empty", false)) {
            const auto& slots = printer->second.slots;
            const auto  known = std::find_if(slots.begin(), slots.end(), [&](const PrinterSlot& place) { return place.id == slot; });
            printer->second.empty[slot] = known == slots.end() ? std::string() : reported_filament(*known);
        }
        return {};
    }
    FilamentSpool* spool = find_spool(id);
    if (!spool || spool->archived)
        return "This spool is no longer available.";
    for (const auto& [other_key, other] : m_printers)
        for (const PrinterSlot& place : other.slots) {
            const auto used = other.spools.find(place.id);
            if (used != other.spools.end() && used->second == id && (other_key != key || place.id != slot))
                return "This spool is in use in " + other.name + ", " + place.label + ". Remove it there first.";
        }
    unassign(id); // It can still be in a slot that its printer no longer has
    printer->second.spools[slot] = id;
    printer->second.empty.erase(slot);

    // Usage of the running print from before the spool was chosen belongs to it.
    const auto print = m_prints.find(key);
    if (print != m_prints.end())
        for (UsageLine& line : print->second.lines)
            if (line.spool_id == 0 && line.slot == slot) {
                line.spool_id   = id;
                line.spool_name = spool_name(id);
                spool->remaining -= line.grams;
            }
    return {};
}

std::string FilamentInventory::record_usage(const json& command, std::int64_t now)
{
    FilamentSpool* spool = find_spool(value_or(command, "spool", 0));
    const double   grams = value_or(command, "grams", 0.);
    if (!spool)
        return "This spool no longer exists.";
    if (!in_range(grams, 0.01, MAX_WEIGHT))
        return "Enter how many grams were used.";
    spool->remaining -= grams;
    UsageEntry entry;
    entry.time   = now;
    entry.file   = trimmed(command, "note");
    entry.result = "manual";
    entry.lines.push_back({"", spool->id, spool_name(spool->id), grams});
    add_history(std::move(entry));
    return {};
}

std::string FilamentInventory::edit_usage(const json& command)
{
    const int  id    = value_or(command, "entry", 0);
    const int  index = value_or(command, "line", -1);
    const auto entry = std::find_if(m_history.begin(), m_history.end(), [id](const auto& candidate) { return candidate.id == id; });
    if (entry == m_history.end() || index < 0 || index >= static_cast<int>(entry->lines.size()))
        return "This history entry no longer exists.";
    UsageLine&   line     = entry->lines[index];
    const int    spool_id = value_or(command, "spool", line.spool_id);
    const double grams    = value_or(command, "grams", line.grams);
    if (!in_range(grams, 0, MAX_WEIGHT))
        return "Enter how many grams were used.";
    FilamentSpool* charged = find_spool(spool_id);
    if (spool_id != 0 && spool_id != line.spool_id && !charged)
        return "This spool no longer exists.";
    if (FilamentSpool* previous = find_spool(line.spool_id))
        previous->remaining += line.grams;
    if (charged)
        charged->remaining -= grams;
    keep_entry(id);
    if (spool_id != line.spool_id)
        line.spool_name = spool_name(spool_id);
    line.spool_id = spool_id;
    line.meters   = line.grams > 0 ? line.meters * grams / line.grams : 0;
    line.grams    = grams;
    return {};
}

std::string FilamentInventory::delete_usage(const json& command)
{
    const int  id    = value_or(command, "entry", 0);
    const int  index = value_or(command, "line", -1);
    const auto entry = std::find_if(m_history.begin(), m_history.end(), [id](const auto& candidate) { return candidate.id == id; });
    if (entry == m_history.end() || index < 0 || index >= static_cast<int>(entry->lines.size()))
        return "This history entry no longer exists.";
    if (FilamentSpool* spool = find_spool(entry->lines[index].spool_id); spool && value_or(command, "refund", false))
        spool->remaining += entry->lines[index].grams;
    keep_entry(id);
    entry->lines.erase(entry->lines.begin() + index);
    if (entry->lines.empty())
        m_history.erase(entry);
    return {};
}

void FilamentInventory::keep_entry(int id)
{
    for (auto& [printer, last] : m_ended)
        if (last.entry == id)
            last.entry = -1;
}

bool FilamentInventory::set_printer_slots(const std::string& key, const std::string& name, std::vector<PrinterSlot> slots)
{
    const auto known = m_printers.find(key);
    const auto same  = [](const PrinterSlot& a, const PrinterSlot& b) {
        return a.id == b.id && a.label == b.label && a.type == b.type && a.color == b.color;
    };
    if (known != m_printers.end() && (name.empty() || known->second.name == name) &&
        std::equal(slots.begin(), slots.end(), known->second.slots.begin(), known->second.slots.end(), same))
        return false;
    reload_if_changed();
    InventoryPrinter& printer = m_printers[key];
    if (!name.empty() || printer.name.empty())
        printer.name = name.empty() ? key : name;
    printer.slots = std::move(slots);
    for (const PrinterSlot& slot : printer.slots) {
        const auto        empty    = printer.empty.find(slot.id);
        const std::string filament = reported_filament(slot);
        if (empty == printer.empty.end() || empty->second == filament)
            continue;
        if (filament.empty())
            empty->second.clear(); // From now on any filament is a new one
        else
            printer.empty.erase(empty);
    }
    save();
    return true;
}

void FilamentInventory::charge(const std::string& printer, TrackedPrint& print, const std::string& slot, double grams, double meters)
{
    const int id   = spool_in_slot(printer, slot);
    auto      line = std::find_if(print.lines.begin(), print.lines.end(),
                                  [&](const UsageLine& candidate) { return candidate.slot == slot && candidate.spool_id == id; });
    if (line == print.lines.end())
        line = print.lines.insert(print.lines.end(), UsageLine{slot, id, spool_name(id)});
    line->grams += grams;
    line->meters += meters;
    if (FilamentSpool* spool = find_spool(id))
        spool->remaining -= grams;
}

bool FilamentInventory::charge_plan(const std::string& printer, TrackedPrint& print, bool all)
{
    bool charged = false;
    for (const PlannedFilament& planned : print.plan) {
        double used = 0;
        for (const UsageLine& line : print.lines)
            if (line.slot == planned.slot)
                used += line.grams;
        const double grams = planned.grams * print.fraction - used;
        if (grams >= MIN_CHARGE || (all && grams > 0)) {
            charge(printer, print, planned.slot, grams, planned.meters * grams / planned.grams);
            charged = true;
        }
    }
    return charged;
}

// Charges a print that ended before its progress moved with what the printer counted, which can be nothing.
void FilamentInventory::charge_start(const std::string& printer, TrackedPrint& print)
{
    auto planned = std::find_if(print.plan.begin(), print.plan.end(), [&](const auto& filament) { return filament.slot == print.loaded_slot; });
    if (planned == print.plan.end())
        planned = print.plan.begin();
    double meters = print.length / 1000;
    double total  = 0;
    for (const PlannedFilament& filament : print.plan)
        total += filament.meters;
    // A counter that is far ahead of the progress is that of another job.
    if (!(planned->meters > 0) || meters > total / 2)
        meters = 0;
    charge(printer, print, planned->slot, meters * planned->grams / std::max(planned->meters, 1e-6), meters);
}

void FilamentInventory::start_print(const std::string& printer, const std::string& file, std::vector<PlannedFilament> plan, std::int64_t now)
{
    reload_if_changed();
    if (const auto running = m_prints.find(printer); running != m_prints.end()) {
        const TrackedPrint& other = running->second;
        if (other.plan.empty() && same_file(other.file, file) && now - other.started <= START_TIMEOUT) {
            // The printer reported this very print before the slicer did. Count it by its plan instead.
            for (const UsageLine& line : other.lines)
                if (FilamentSpool* spool = find_spool(line.spool_id))
                    spool->remaining += line.grams;
            m_prints.erase(running);
        } else {
            // The printer took a new job, so the previous one is over.
            finish_print(printer, other.fraction >= FINISHED_FRACTION, true, now);
        }
    }
    m_ended.erase(printer);

    TrackedPrint print;
    print.file    = file;
    print.started = now;
    // Two filaments of a plate can come from the same slot.
    for (PlannedFilament& filament : plan) {
        if (!(filament.grams > 0))
            continue;
        const auto same = std::find_if(print.plan.begin(), print.plan.end(), [&](const auto& other) { return other.slot == filament.slot; });
        if (same == print.plan.end())
            print.plan.push_back(std::move(filament));
        else {
            // A length that covers only a part of the weight is of no use.
            same->meters = same->meters > 0 && filament.meters > 0 ? same->meters + filament.meters : 0;
            same->grams += filament.grams;
        }
    }
    if (std::string& name = m_printers[printer].name; name.empty())
        name = printer;
    m_prints[printer] = std::move(print);
    save();
}

bool FilamentInventory::report_print(const std::string& printer, const PrintReport& report, std::int64_t now)
{
    if (!report.active && !has_active_print(printer))
        return false;
    bool changed = reload_if_changed();
    auto it      = m_prints.find(printer);

    if (!report.active) {
        if (it == m_prints.end())
            return changed;
        TrackedPrint& print = it->second;
        if (print.last_seen == 0) {
            // The printer has not started yet. Its state is that of the previous job.
            const bool watched = print.idle_seen > 0 && now - print.idle_seen <= MAX_REPORT_GAP;
            print.idle_seen    = now;
            if (now - print.started < START_TIMEOUT)
                return changed;
            // Watched all along, the printer never ran it. Otherwise it may have finished while the app was closed.
            print.fraction = watched ? 0 : 1;
            finish_print(printer, !watched, true, now);
        } else {
            const std::int64_t ended = report.idle_since > 0 ? report.idle_since : now;
            const double       seen  = static_cast<double>(print.last_seen - print.started);
            const std::int64_t gap   = ended - print.last_seen;
            // It went on unseen since the last report, for longer if the app was closed. Expect it to have kept its pace.
            const double pace     = seen > 0 && print.fraction > 0 ? print.fraction / seen : 1 / static_cast<double>(MAX_REPORT_GAP);
            const double expected = std::min(1., print.fraction + pace * static_cast<double>(gap));
            const bool   finished = report.finished || expected >= FINISHED_FRACTION;
            const bool   guessed  = gap > MAX_REPORT_GAP && !report.finished && print.fraction < FINISHED_FRACTION;
            if (finished)
                print.fraction = 1;
            else if (guessed)
                print.fraction = expected;
            finish_print(printer, finished, guessed, ended);
        }
        save();
        return true;
    }

    if (it != m_prints.end() && it->second.last_seen != 0 && different_jobs(it->second.key, report.key)) {
        it->second.fraction = 1;
        finish_print(printer, true, true, now);
        it = m_prints.end();
    }
    // Until a new print starts, the printer can still show the job before it. A new one can also have another name there.
    if (it != m_prints.end() && it->second.last_seen == 0 && now - it->second.started < START_TIMEOUT &&
        !same_file(it->second.file, report.file)) {
        const auto before = std::find_if(m_history.begin(), m_history.end(), [&](const UsageEntry& entry) { return entry.printer == printer; });
        if (report.fraction < 0 || report.fraction >= FINISHED_FRACTION ||
            (before != m_history.end() && same_file(before->file, report.file)))
            return changed;
    }
    if (it == m_prints.end() && resume_print(printer, report, now)) {
        it = m_prints.find(printer);
        if (it == m_prints.end())
            return changed;
        changed = true;
    }
    if (it == m_prints.end()) {
        it                 = m_prints.emplace(printer, TrackedPrint()).first;
        it->second.file    = report.file;
        it->second.started = now;
        changed            = true;
    }
    TrackedPrint& print = it->second;
    changed |= print.last_seen == 0;
    if (!report.key.empty())
        print.key = report.key;
    if (!report.loaded_slot.empty())
        print.loaded_slot = report.loaded_slot;
    print.last_seen = now;
    print.reported  = std::max(print.reported, std::min(1., report.fraction));
    print.length    = std::max(print.length, report.filament_mm);
    if (report.fraction > print.fraction)
        print.fraction = std::min(1., report.fraction);

    if (!print.plan.empty()) {
        changed |= charge_plan(printer, print);
    } else {
        const bool   by_weight = report.filament_g >= 0;
        const double count     = by_weight ? report.filament_g : report.filament_mm;
        double       grams     = count - print.counted;
        const double meters    = by_weight ? 0 : grams / 1000;
        if (!by_weight)
            grams *= grams_per_meter(printer, report.loaded_slot) / 1000;
        if (grams >= MIN_CHARGE) {
            charge(printer, print, report.loaded_slot, grams, meters);
            print.counted = count;
            changed       = true;
        }
    }
    if (changed)
        save();
    return changed;
}

bool FilamentInventory::resume_print(const std::string& printer, const PrintReport& report, std::int64_t now)
{
    const auto last = m_ended.find(printer);
    if (last == m_ended.end())
        return false;
    const TrackedPrint& print       = last->second.print;
    const bool          same_source = !print.key.empty() && !report.key.empty() &&
                             print.key.substr(0, print.key.find(':')) == report.key.substr(0, report.key.find(':'));
    if (same_source ? print.key != report.key : !same_file(print.file, report.file))
        return false;
    // All of a finished print is charged, and an entry that the user changed stays as it is. The printer can show such a job
    // again at any time, such as when the app is opened the next day.
    const bool settled = print.fraction >= FINISHED_FRACTION || last->second.entry < 0;
    if (settled && print.length > 0 && report.filament_mm >= 0.9 * print.length)
        return true;
    // The same file can be printed again, which shows in readings that start over.
    if (report.fraction >= 0 ? report.fraction < print.reported - 0.02 : report.filament_mm >= 0 && report.filament_mm < print.length / 2)
        return false;
    if (report.fraction < 0 && (settled || (report.filament_mm < 0 && report.filament_g < 0)))
        return true; // Can't tell yet
    if (report.fraction < FINISHED_FRACTION && now - last->second.time > MAX_RESUME_GAP)
        return false;
    if (settled)
        return true;
    const int entry   = last->second.entry;
    m_prints[printer] = std::move(last->second.print);
    m_ended.erase(last);
    m_history.erase(std::remove_if(m_history.begin(), m_history.end(), [entry](const auto& candidate) { return candidate.id == entry; }),
                    m_history.end());
    return true;
}

void FilamentInventory::finish_print(const std::string& printer, bool completed, bool estimated, std::int64_t now)
{
    const auto it = m_prints.find(printer);
    if (it == m_prints.end())
        return;
    charge_plan(printer, it->second, true);
    if (it->second.lines.empty() && !it->second.plan.empty())
        charge_start(printer, it->second);
    EndedPrint last{it->second, now, 0};
    if (completed)
        last.print.fraction = 1;
    if (!it->second.lines.empty()) {
        UsageEntry entry;
        entry.time      = now;
        entry.printer   = printer;
        entry.file      = it->second.file;
        entry.result    = completed ? "finished" : "stopped";
        entry.estimated = estimated;
        entry.lines     = std::move(it->second.lines);
        add_history(std::move(entry));
        last.entry = m_history.front().id;
    }
    m_ended[printer] = std::move(last);
    m_prints.erase(it);
}

void FilamentInventory::add_history(UsageEntry entry)
{
    entry.id = m_next_id++;
    m_history.insert(m_history.begin(), std::move(entry));
    if (m_history.size() > MAX_HISTORY)
        m_history.resize(MAX_HISTORY);
}

} // namespace Slic3r
