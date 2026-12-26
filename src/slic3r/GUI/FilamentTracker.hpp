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
    std::string                                 ace_status; // Answer to a change of an ACE slot
};
KobraFilamentUpdate parse_kobra_filament_update(const nlohmann::json& message);

// The material name that the ACE knows for a filament type, or empty when it has none.
std::string kobra_material_type(const std::string& type);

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

private:
    void handle_kobra_message(const nlohmann::json& message);
    void on_timer(wxTimerEvent& event);
    void poll_kobra();
    void poll_device_printers();
    bool update_slots(MachineObject& machine, const std::string& printer);

    void send(const nlohmann::json& message);
    void send_state();
    void send_presets();
    void send_notice(bool ok, const std::string& text);
    void write_kobra_slot(const std::string& slot);
    void search_catalog(const std::string& query);
    void load_catalog();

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
    bool                                 m_kobra_slot_pending = false;

    std::shared_ptr<const FilamentCatalog> m_catalog;
    bool                                   m_catalog_loading = false;
    std::string                            m_catalog_query; // Waiting for the catalog
    std::shared_ptr<int>                   m_alive = std::make_shared<int>(0); // Expires with this, for work on other threads
};

}} // namespace Slic3r::GUI
