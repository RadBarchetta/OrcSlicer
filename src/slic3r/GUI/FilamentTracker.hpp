#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <wx/event.h>
#include <wx/timer.h>

#include "slic3r/Utils/FilamentCatalog.hpp"
#include "slic3r/Utils/FilamentInventory.hpp"

namespace Slic3r {
class MachineObject;

namespace GUI {

// What one message of the Anycubic plugin says about filament. Absent parts were not in the message.
struct KobraFilamentUpdate
{
    std::optional<std::vector<PrinterSlot>>     slots;
    std::string                                 loaded_slot;
    std::optional<PrintReport>                  report;
    std::optional<std::vector<PlannedFilament>> started;
    std::string                                 started_file;
    std::optional<std::int64_t>                 cloud_printer;
    bool                                        has_rack = false; // Whether `slots` has a reading of the rack
    std::string                                 ace_status; // Answer to a command for the ACE
    std::string                                 ace_detail;
    std::string                                 slot_state; // "changing" or "changed", about `slot`
    PrinterSlot                                 slot;
};
KobraFilamentUpdate parse_kobra_filament_update(const nlohmann::json& message);

// The material names that an ACE slot of the Kobra S1 Max can have, as Anycubic Slicer Next offers them.
const std::vector<std::string>& kobra_materials();

// The name to set on an ACE slot for a material, or empty when none is close.
std::string kobra_material_type(const FilamentMaterial& material);

struct AmsPreset
{
    std::string alias;
    std::string type;
};
// The index of the preset that describes a material best to a Bambu printer, or -1.
int choose_ams_preset(const std::vector<AmsPreset>& presets, const FilamentMaterial& material);

// Keeps the filament inventory up to date with the printers and serves the Filament page. Owned by the main window
// and used from the main thread, except where noted.
class FilamentTracker : public wxEvtHandler
{
public:
    using Listener = std::function<void(const nlohmann::json&)>;

    FilamentTracker();
    ~FilamentTracker() override;

    // Hands over a message of the Anycubic plugin. Called from any thread.
    static void on_kobra_message(const std::string& message);

    // The page to send updates to, for as long as it exists.
    void set_page(std::weak_ptr<Listener> page) { m_page = std::move(page); }
    void on_page_message(const nlohmann::json& message);

    // A print about to be sent to a printer of the Device tab, and that it was sent.
    void expect_print(const std::string& dev_id, const std::string& file, std::vector<PlannedFilament> plan);
    void print_sent(const std::string& dev_id);

    // The material of the spool that is assigned to a slot of the Kobra, or null.
    const FilamentMaterial* kobra_material(int slot_index) const;
    // Whether the user set a slot of the Kobra as empty, whatever the printer reports.
    bool is_kobra_slot_empty(int slot_index) const;
    // "Set empty" on the Device page.
    void set_kobra_slot_empty(const std::string& slot);

private:
    void handle_kobra_message(const nlohmann::json& message);
    void on_timer(wxTimerEvent& event);
    void poll_kobra();
    void poll_device_printers();
    bool update_slots(MachineObject& machine, const std::string& printer);

    void send(const nlohmann::json& message);
    void send_state();
    // What the Device page shows of the inventory: the spool of the rack, the slots that the user set as empty, and the
    // weight of a meter of the loaded filament.
    void send_to_kobra_page();
    void send_presets();
    void send_notice(bool ok, const std::string& text);
    // Pass the color and material of an assigned spool on to its slot.
    // Once the ACE is disconnected, the Kobra prints from the rack, so tell it what is there.
    void fill_kobra_rack();
    void write_kobra_slot(const std::string& slot);
    void write_ams_slot(const std::string& printer, const std::string& slot);
    // Takes the color and material off a slot that was set as empty.
    void reset_ams_slot(const std::string& printer, const std::string& slot);
    void search_catalog(const std::string& query);
    void load_catalog();

    // A slot that was told to change. It is done when the printer reports the new color and material.
    struct SlotChange
    {
        enum class Stage { Queued, Sent, Answered };

        std::string    printer;
        std::string    slot;
        std::string    type;
        std::string    color;       // #RRGGBB
        std::string    filament_id; // Bambu printers only
        nlohmann::json message;     // For the Anycubic plugin. Null when the change was not started here.
        std::int64_t   deadline = 0;
        Stage          stage    = Stage::Queued;
    };
    // These return whether the page has something new to show.
    bool follow_kobra_slot(const PrinterSlot& slot, bool changed);
    bool answer_kobra_change(const std::string& status, const std::string& detail);
    bool finish_slot_changes(const std::string& printer, const std::vector<PrinterSlot>& slots);
    bool reports_filament(const SlotChange& change) const;
    void send_kobra_changes();
    void forget_slot_change(const std::string& printer, const std::string& slot);
    void poll_slot_changes();

    struct ExpectedPrint
    {
        std::string                  file;
        std::vector<PlannedFilament> plan;
    };

    FilamentInventory                    m_inventory;
    wxTimer                              m_timer;
    std::weak_ptr<Listener>              m_page;
    std::map<std::string, ExpectedPrint> m_expected;   // By device ID
    std::map<std::string, std::int64_t>  m_idle_since; // By printer, while a tracked print seems to be over
    std::string                          m_kobra_loaded_slot;
    std::optional<std::int64_t>          m_kobra_cloud_printer;
    std::int64_t                         m_kobra_heard_from = 0;
    std::int64_t                         m_kobra_asked      = 0;
    std::vector<SlotChange>              m_changes;
    std::optional<bool>                  m_fill_kobra_rack; // Whether to do so when no ACE is connected. Unset until the first report.

    std::shared_ptr<const FilamentCatalog> m_catalog;
    bool                                   m_catalog_loading = false;
    std::string                            m_catalog_query; // Waiting for the catalog
    std::shared_ptr<int>                   m_alive = std::make_shared<int>(0); // Expires with this, for work on other threads
};

}} // namespace Slic3r::GUI
