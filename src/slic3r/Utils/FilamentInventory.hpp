#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {

// A filament product, such as "Polymaker PolyLite PLA, Teal". Several spools can share one.
struct FilamentMaterial
{
    int         id = 0;
    std::string manufacturer;
    std::string name;
    std::string type  = "PLA";
    std::string color = "#808080"; // #RRGGBB
    std::string preset;            // Filament preset to slice with, may be empty
    std::string ace_type;          // Material name to set on an ACE slot, or empty to derive it
    std::string notes;
    double      diameter     = 1.75; // mm
    double      density      = 1.24; // g/cm3
    double      net_weight   = 1000; // g of filament on a new spool
    double      spool_weight = 0;    // g of the empty spool, 0 when unknown
    double      price        = 0;    // for a new spool
    int         nozzle_temp  = 0;    // °C recommended by the manufacturer, 0 when unknown
    int         bed_temp     = 0;
};

// What the filament preset of a material says. The slicer calculates with these numbers, so they win over those of the
// material, which are for reference.
struct FilamentProfile
{
    std::string type;
    double      density     = 0; // g/cm3, 0 when the preset has none
    double      diameter    = 0; // mm
    int         nozzle_low  = 0; // °C, 0 when unknown
    int         nozzle_high = 0;
    int         bed_low     = 0; // The coolest and the hottest plate
    int         bed_high    = 0;
};
nlohmann::json to_json(const FilamentProfile& profile);

struct FilamentSpool
{
    int         id          = 0;
    int         material_id = 0;
    int         number      = 0;    // Tells spools of the same material apart, counted from 1 for each material
    double      initial     = 1000; // g
    // g. Goes below zero when more was charged than the spool was thought to hold, so that a refund is exact.
    double      remaining = 1000;
    double      spool_weight = -1; // g of the empty spool that this filament is on, negative for the one of the material
    std::string location;
    std::string lot;
    std::string purchased; // YYYY-MM-DD
    std::string notes;
    bool        archived = false;
};

// A slot as the printer reports it. Printers that know only a material and a color report just those.
struct PrinterSlot
{
    std::string id;    // "<unit>:<slot>", such as "0:2"
    std::string label; // "ACE 1, slot 3"
    std::string type;  // Empty when the printer reports no filament
    std::string color; // #RRGGBB or empty
};

struct InventoryPrinter
{
    std::string                name;
    std::vector<PrinterSlot>   slots;
    std::map<std::string, int> spools; // Slot id -> spool id
    // Slots that the user set as empty -> the filament that the printer reported then. Meant for spool holders without
    // a sensor, which keep their last color and material when the spool is gone.
    std::map<std::string, std::string> empty;
};

// Filament a print takes from one slot, according to the slicer.
struct PlannedFilament
{
    std::string slot;
    double      grams  = 0;
    double      meters = 0; // 0 when unknown
};

// Filament charged to one spool. A spool of 0 is usage that no spool has been charged for.
struct UsageLine
{
    std::string slot;
    int         spool_id = 0;
    std::string spool_name; // Kept for the history after the spool is deleted
    double      grams  = 0;
    double      meters = 0; // As the slicer or the printer counted it, 0 when unknown
};

struct UsageEntry
{
    int                    id = 0;
    std::int64_t           time = 0;
    std::string            printer; // Empty for usage entered by hand
    std::string            file;
    std::string            result;  // "finished", "stopped" or "manual"
    bool                   estimated = false; // The end of the print was not seen
    std::vector<UsageLine> lines;
};

// A print whose filament is being subtracted.
struct TrackedPrint
{
    std::string                  file;
    std::string                  key; // What the printer calls the job, once seen
    std::int64_t                 started   = 0;
    std::int64_t                 last_seen = 0; // 0 until the printer reports the job
    double                       fraction  = 0; // Highest progress reported, 0 to 1
    double                       reported = 0; // Like `fraction`, without the guesses about what went on unseen
    double                       length   = 0; // mm, the longest that the printer reported
    double                       counted = 0; // What the counter in PrintReport showed when last charged, without a plan
    std::int64_t                 idle_seen = 0; // When the printer was last seen without a job before it reported this one
    std::string                  loaded_slot;   // The last one that the printer reported
    std::vector<PlannedFilament> plan;  // Empty for a print that was not sent from here
    std::vector<UsageLine>       lines; // What has been charged so far
};

// The print that a printer had last. Printers can report a job again after it seemed to be over.
struct EndedPrint
{
    TrackedPrint print;
    std::int64_t time  = 0;
    int          entry = 0; // In the history. 0 when it used nothing, -1 once the user changed the entry.
};

// One status report of a printer.
struct PrintReport
{
    std::int64_t idle_since = 0; // When the printer was first seen without a job, 0 for just now
    bool        active = false;
    std::string key;          // "<source>:<name>", changes when another job runs. Empty when unknown.
    std::string file;
    double      fraction    = -1; // 0 to 1, negative when unknown
    // For a print that was not sent from here: the filament used so far, by length or by weight. Negative when unknown.
    double      filament_mm = -1;
    double      filament_g  = -1;
    std::string loaded_slot;      // Slot that feeds the nozzle, when known
    bool        finished = false; // The printer says that the job completed
};

// The user's filament supply: materials, spools, the spool in each printer slot, and what prints used.
//
// The printer never sees any of this. An Anycubic ACE stores just a material and a color per slot, so the
// manufacturer and the rest live here, keyed by printer and slot. Has no GUI dependency, and is not thread-safe:
// the app uses it from the main thread.
class FilamentInventory
{
public:
    // Returns the profile of the preset with this name, if there is one.
    using ProfileLookup = std::function<std::optional<FilamentProfile>(const std::string& preset)>;

    explicit FilamentInventory(std::string path, ProfileLookup profiles = {});

    // The whole inventory for the Filament page.
    nlohmann::json state() const;

    // Carries out one command of the Filament page. Returns an empty string, or an untranslated reason for refusing.
    std::string apply(const nlohmann::json& command, std::int64_t now);

    // What a printer reports about its slots. Returns whether anything changed.
    bool set_printer_slots(const std::string& printer, const std::string& name, std::vector<PrinterSlot> slots);

    // Whether the user set the slot as empty. That ends when a spool is assigned or the printer reports another filament.
    bool is_set_empty(const std::string& printer, const std::string& slot) const;
    // Ends it for a slot that was given a color and material. Returns whether anything changed.
    bool clear_set_empty(const std::string& printer, const std::string& slot);

    void start_print(const std::string& printer, const std::string& file, std::vector<PlannedFilament> plan, std::int64_t now);
    // Returns whether anything changed.
    bool report_print(const std::string& printer, const PrintReport& report, std::int64_t now);
    bool has_active_print(const std::string& printer) const { return m_prints.count(printer) != 0; }

    // These return null when there is none.
    const InventoryPrinter* printer(const std::string& key) const;
    const FilamentMaterial* material(int id) const;
    const FilamentMaterial* material_in_slot(const std::string& printer, const std::string& slot) const;
    // What a meter of the filament in a slot weighs: as sliced during a print that was sent from here, else by the
    // profile of the material, else by the material itself. Usual PLA is assumed when no spool is assigned.
    double grams_per_meter(const std::string& printer, const std::string& slot) const;

    // Picks up changes that another window wrote to the file. Returns whether there were any.
    bool reload_if_changed();

private:
    void load();
    void save();
    void parse(const nlohmann::json& data);
    nlohmann::json data() const;

    std::string save_material(const nlohmann::json& fields);
    std::string save_spools(const nlohmann::json& fields);
    std::string set_remaining(const nlohmann::json& command);
    std::string assign(const nlohmann::json& command);
    std::string record_usage(const nlohmann::json& command, std::int64_t now);
    std::string edit_usage(const nlohmann::json& command);
    std::string delete_usage(const nlohmann::json& command);
    // Later reports about the job must not touch a history entry that the user changed.
    void keep_entry(int id);
    void        unassign(int spool_id);

    FilamentMaterial* find_material(int id);
    FilamentSpool*    find_spool(int id);
    std::string       spool_name(int id) const;
    double            empty_spool_weight(const FilamentSpool& spool) const; // 0 when unknown
    int               free_number(int material_id) const;
    int               spool_in_slot(const std::string& printer, const std::string& slot) const;

    void charge(const std::string& printer, TrackedPrint& print, const std::string& slot, double grams, double meters);
    // Charges what the plan says is used by now. Skips amounts too small to be worth a save, unless `all`.
    bool charge_plan(const std::string& printer, TrackedPrint& print, bool all = false);
    void charge_start(const std::string& printer, TrackedPrint& print);
    // Deals with a job that a printer reports while no print is tracked. Returns false when it is a new one.
    bool resume_print(const std::string& printer, const PrintReport& report, std::int64_t now);
    void finish_print(const std::string& printer, bool completed, bool estimated, std::int64_t now);
    void add_history(UsageEntry entry);

    std::string                             m_path;
    ProfileLookup                           m_profiles;
    std::string                             m_file_error; // Shown on the page until a save succeeds
    std::pair<std::int64_t, std::uint64_t>  m_file_stamp{0, 0}; // Time and size of the file as last read or written
    int                                     m_next_id = 1;
    std::vector<FilamentMaterial>           m_materials;
    std::vector<FilamentSpool>              m_spools;
    std::map<std::string, InventoryPrinter> m_printers;
    std::map<std::string, TrackedPrint>     m_prints; // By printer
    std::map<std::string, EndedPrint>       m_ended;  // By printer
    std::vector<UsageEntry>                 m_history; // Newest first
};

} // namespace Slic3r
