#include <mutex>
#include "Tab.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/Utils/bambu_networking.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include "slic3r/GUI/Monitor.hpp"
#include "slic3r/GUI/Widgets/StateColor.hpp"
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "slic3r/GUI/Field.hpp"
#include <cstddef>
#include "slic3r/GUI/SelectMachinePop.hpp"
#include "slic3r/GUI/HMSPanel.hpp"
#include "slic3r/GUI/Tabbook.hpp"
#include "slic3r/GUI/StatusPanel.hpp"
#include "slic3r/GUI/UpgradePanel.hpp"
#include "slic3r/GUI/Widgets/SideTools.hpp"
#include <nlohmann/json.hpp>
#include <wx/app.h>
#include <wx/bookctrl.h>
#include <wx/button.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/panel.h>
#include <wx/notebook.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

#include <wx/bmpcbox.h>
#include <wx/bmpbuttn.h>
#include <wx/string.h>
#include <wx/timer.h>
#include <wx/treectrl.h>
#include <wx/imaglist.h>
#include <wx/settings.h>
#include <wx/stattext.h>
#include <wx/filedlg.h>
#include <wx/wupdlock.h>
#include <wx/dataview.h>
#include <wx/tglbtn.h>

#include "wxExtensions.hpp"
#include "ProcessRunner.hpp"
#include "libslic3r/Utils.hpp"
#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "MediaPlayCtrl.h"
#include "MediaFilePanel.h"
#include "BindDialog.hpp"

#include "DeviceCore/DevManager.h"

#include <boost/log/trivial.hpp>
#include "slic3r/GUI/DeviceCore/DevHMS.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/HMS.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/pluginTypes/pages/PagesPluginCapability.hpp"
#include "slic3r/GUI/KobraCloudPrintHost.hpp"

using json = nlohmann::json;

namespace Slic3r {
namespace GUI {

#define REFRESH_INTERVAL       1000

bool kobra_s1_max_preset_selected()
{
    const auto* presets = wxGetApp().preset_bundle;
    return presets && presets->printers.get_edited_preset().config.opt_string("printer_model") == "Anycubic Kobra S1 Max";
}

namespace {

const PluginCapabilityId kobra_cloud_page{
    PluginCapabilityType::Pages, "Anycubic Cloud", make_local_plugin_key("anycubic_cloud_any")
};

} // namespace

static std::shared_ptr<PagesPluginCapability> kobra_page()
{
    return std::dynamic_pointer_cast<PagesPluginCapability>(PluginManager::instance().get_plugin_capability(kobra_cloud_page));
}

void post_to_kobra_page(const std::string& message)
{
    if (const auto page = kobra_page())
        page->post_message(message);
}

bool send_kobra_plugin_message(const std::string& message)
{
    const auto page = kobra_page();
    if (!page)
        return false;
    try {
        page->on_message(message);
        return true;
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": the Anycubic plugin rejected a message: " << error.what();
    }
    return false;
}

bool apply_kobra_cloud_print_host(DynamicPrintConfig& config)
{
    if (config.opt_string("printer_model") != "Anycubic Kobra S1 Max" ||
        !config.opt_string("print_host").empty() || wxGetApp().app_config->get_stealth_mode())
        return false;

    auto& plugins = PluginManager::instance();
    if (!plugins.get_plugin_capability(kobra_cloud_page))
        return false;
    const auto entry = plugins.get_config().get_config(kobra_cloud_page);
    if (!entry || !entry->config.is_object())
        return false;
    const auto key = entry->config.find("bridge_api_key");
    if (key == entry->config.end() || !key->is_string() || key->get_ref<const std::string&>().empty())
        return false;

    config.set_key_value("print_host", new ConfigOptionString("127.0.0.1:5766"));
    config.set_key_value("host_type", new ConfigOptionEnum<PrintHostType>(htOctoPrint));
    config.set_key_value("printhost_apikey", new ConfigOptionString(key->get<std::string>()));
    return true;
}

namespace {
std::mutex kobra_lan_target_mutex;
bool kobra_lan_active = false;
std::string kobra_lan_target;
}

void set_kobra_lan_print_target(bool active, std::string target)
{
    std::lock_guard lock(kobra_lan_target_mutex);
    kobra_lan_active = active;
    kobra_lan_target = std::move(target);
}

std::string kobra_cloud_selected_printer()
{
    {
        std::lock_guard lock(kobra_lan_target_mutex);
        if (kobra_lan_active)
            return kobra_lan_target.empty() ? std::string() : "lan:" + kobra_lan_target;
    }
    PluginDescriptor plugin;
    if (!PluginManager::instance().try_get_valid_plugin_descriptor(kobra_cloud_page.plugin_key, plugin))
        return {};
    const auto path = boost::filesystem::path(plugin.entry_path).parent_path() / "state.json";
    boost::nowide::ifstream input(path.string());
    if (!input)
        return {};
    const auto state = json::parse(input, nullptr, false);
    if (!state.is_object())
        return {};
    const auto printer = state.find("printer");
    if (printer == state.end() || !printer->is_object())
        return {};
    const auto model = printer->find("model");
    const auto id = printer->find("id");
    if (model == printer->end() || (!(*model == "Anycubic Kobra S1 Max") && !(*model == "Kobra S1 Max")) ||
        id == printer->end() || !(id->is_number_integer() || id->is_string()))
        return {};
    return id->dump();
}

namespace {

class KobraCloudPanel final : public wxPanel
{
public:
    explicit KobraCloudPanel(wxWindow* parent) : wxPanel(parent), m_timer(this)
    {
        const int gap = FromDIP(16);
        m_fallback = new wxPanel(this);
        auto* layout = new wxBoxSizer(wxVERTICAL);
        auto* title = new wxStaticText(m_fallback, wxID_ANY, _L("Anycubic Kobra S1 Max Cloud"));
        layout->Add(title, 0, wxALL, gap);

        auto* setup = new wxStaticText(m_fallback, wxID_ANY,
            _L("Install and activate anycubic_cloud_any.py in Plugins to use the cloud dashboard."));
        layout->Add(setup, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, gap);
        m_refresh = new wxButton(m_fallback, wxID_ANY, _L("Refresh cloud status"));
        layout->Add(m_refresh, 0, wxLEFT | wxRIGHT | wxBOTTOM, gap);
        m_status = new wxStaticText(m_fallback, wxID_ANY, _L("Refresh to check the printer on your Anycubic account."));
        layout->Add(m_status, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, gap);
        m_fallback->SetSizer(layout);
        auto* host_layout = new wxBoxSizer(wxVERTICAL);
        host_layout->Add(m_fallback, 1, wxEXPAND);
        SetSizer(host_layout);

        m_refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { refresh_status(); });
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { show_result(); }, m_timer.GetId());
    }

    void update_dashboard(bool active)
    {
        auto* frame = wxGetApp().mainframe;
        if (!frame)
            return;
        if (!active)
            frame->plugin_pages().unmount_page(kobra_cloud_page, *this);
        const bool mounted = active && frame->plugin_pages().mount_page(kobra_cloud_page, *this);
        if (m_fallback->Show(!mounted))
            Layout();
    }

private:
    void refresh_status()
    {
        if (m_request.valid())
            return;

        const char* python = std::getenv("SCHNITTSLICER_ANYCUBIC_PYTHON");
        if (!python || !*python) {
            m_status->SetLabel(_L("Set SCHNITTSLICER_ANYCUBIC_PYTHON to the Python 3.13 environment for the cloud client."));
            Layout();
            return;
        }

        try {
            const auto script = (boost::filesystem::path(resources_dir()) / "anycubic_cloud" / "status.py").string();
            m_request = std::async(std::launch::async, ProcessRunner::run_sync, std::string(python),
                                   std::vector<std::string>{"-I", script});
        } catch (const std::exception&) {
            m_status->SetLabel(_L("Could not start the Anycubic cloud client."));
            return;
        }
        m_refresh->Disable();
        m_status->SetLabel(_L("Contacting Anycubic Cloud…"));
        m_timer.Start(100);
    }

    void show_result()
    {
        if (!m_request.valid() || m_request.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;

        m_timer.Stop();
        m_refresh->Enable();
        wxString label = _L("Could not retrieve the printer status from Anycubic Cloud.");
        try {
            const auto result = m_request.get();
            if (result.exit_code == 0) {
                const auto response = json::parse(result.stdout_output);
                const auto status = response.at("status").get<std::string>();
                if (status == "configuration_required")
                    label = _L("Set SCHNITTSLICER_ANYCUBIC_CONFIG to your Anycubic cloud configuration file.");
                else if (status == "dependency_missing")
                    label = _L("Install the Anycubic cloud client in the configured Python environment.");
                else if (status == "credentials_rejected")
                    label = _L("Anycubic Cloud rejected the supplied credentials.");
                else if (status == "missing_printer")
                    label = _L("This Anycubic account has no Kobra S1 Max.");
                else if (status == "ok") {
                    wxString details;
                    for (const auto& printer : response.at("printers")) {
                        const auto name = wxString::FromUTF8(printer.at("name").get<std::string>());
                        const auto& nozzle = printer.at("nozzle");
                        const auto& bed = printer.at("bed");
                        const auto nozzle_label = nozzle.is_number() ? wxString::Format(_L("%.1f °C"), nozzle.get<double>()) : _L("Unavailable");
                        const auto bed_label = bed.is_number() ? wxString::Format(_L("%.1f °C"), bed.get<double>()) : _L("Unavailable");
                        if (!details.empty())
                            details += "\n\n";
                        details += wxString::Format(_L("%s\nNozzle temperature: %s\nBed temperature: %s"),
                                                    name, nozzle_label, bed_label);
                    }
                    if (!details.empty())
                        label = details;
                }
            }
        } catch (const std::exception&) {
            // Do not display raw output because cloud errors can include account data.
        }
        m_status->SetLabelText(label);
        Layout();
    }

    wxPanel* m_fallback;
    wxButton* m_refresh;
    wxStaticText* m_status;
    wxTimer m_timer;
    std::future<ProcessRunner::SyncResult> m_request;
};

} // namespace

AddMachinePanel::AddMachinePanel(wxWindow* parent, wxWindowID id, const wxPoint& pos, const wxSize& size, long style, const wxString& name)
    : wxPanel(parent, id, pos, size, style)
{
    this->SetBackgroundColour(0xEEEEEE);

    wxBoxSizer* topsizer = new wxBoxSizer(wxVERTICAL);

    topsizer->AddStretchSpacer();

    m_bitmap_empty = new wxStaticBitmap(this, wxID_ANY, wxNullBitmap, wxDefaultPosition, wxDefaultSize, 0);
    m_bitmap_empty->SetBitmap(create_scaled_bitmap("monitor_status_empty", nullptr, 250));
    topsizer->Add(m_bitmap_empty, 0, wxALL | wxALIGN_CENTER_HORIZONTAL, 0);
    topsizer->AddSpacer(46);

    wxBoxSizer* horiz_sizer = new wxBoxSizer(wxHORIZONTAL);
    horiz_sizer->Add(0, 0, 538, 0, 0);

    wxBoxSizer* btn_sizer = new wxBoxSizer(wxVERTICAL);
    m_button_add_machine = new Button(this, "", "monitor_add_machine", FromDIP(24));
    m_button_add_machine->SetCornerRadius(FromDIP(12));
    StateColor button_bg(
        std::pair<wxColour, int>(0xCECECE, StateColor::Pressed),
        std::pair<wxColour, int>(0xCECECE, StateColor::Hovered),
        std::pair<wxColour, int>(this->GetBackgroundColour(), StateColor::Normal)
    );
    m_button_add_machine->SetBackgroundColor(button_bg);
    m_button_add_machine->SetBorderColor(0x909090);
    m_button_add_machine->SetMinSize(wxSize(96, 39));
    btn_sizer->Add(m_button_add_machine, 0, wxALL | wxALIGN_CENTER_HORIZONTAL, 5);
    m_staticText_add_machine = new wxStaticText(this, wxID_ANY, _L("click to add machine"), wxDefaultPosition, wxDefaultSize, 0);
    m_staticText_add_machine->Wrap(-1);
    m_staticText_add_machine->SetForegroundColour(0x909090);
    btn_sizer->Add(m_staticText_add_machine, 0, wxALL | wxALIGN_CENTER_HORIZONTAL, 5);

    horiz_sizer->Add(btn_sizer);
    horiz_sizer->Add(0, 0, 624, 0, 0);

    topsizer->Add(horiz_sizer, 0, wxEXPAND, 0);

    topsizer->AddStretchSpacer();

    this->SetSizer(topsizer);
    this->Layout();

    // Connect Events
    m_button_add_machine->Connect(wxEVT_COMMAND_BUTTON_CLICKED, wxCommandEventHandler(AddMachinePanel::on_add_machine), NULL, this);
}

void AddMachinePanel::msw_rescale() {

}

void AddMachinePanel::on_add_machine(wxCommandEvent& event) {
    // load a url
}

AddMachinePanel::~AddMachinePanel() {
    m_button_add_machine->Disconnect(wxEVT_COMMAND_BUTTON_CLICKED, wxCommandEventHandler(AddMachinePanel::on_add_machine), NULL, this);
}

MonitorPanel::MonitorPanel(wxWindow* parent, wxWindowID id, const wxPoint& pos, const wxSize& size, long style)
    : wxPanel(parent, id, pos, size, style),
    m_select_machine(SelectMachinePopup(this))
{
    SetBackgroundColour(*wxWHITE);
#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__

    init_bitmap();

    init_tabpanel();

    m_main_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_main_sizer->Add(m_tabpanel, 1, wxEXPAND | wxLEFT, 0);
    m_kobra_cloud_panel = new KobraCloudPanel(this);
    m_kobra_cloud_panel->Hide();
    m_main_sizer->Add(m_kobra_cloud_panel, 1, wxEXPAND);
    SetSizerAndFit(m_main_sizer);

    init_timer();

    m_side_tools->get_panel()->Connect(wxEVT_LEFT_DOWN, wxMouseEventHandler(MonitorPanel::on_printer_clicked), NULL, this);

    Bind(wxEVT_TIMER, &MonitorPanel::on_timer, this);
    Bind(wxEVT_SIZE, &MonitorPanel::on_size, this);
    Bind(wxEVT_COMMAND_CHOICE_SELECTED, &MonitorPanel::on_select_printer, this);

    m_select_machine.Bind(EVT_FINISHED_UPDATE_MACHINE_LIST, [this](wxCommandEvent& e) {
        m_side_tools->start_interval();
        });

    Bind(EVT_ALREADY_READ_HMS, [this](wxCommandEvent& e) {
        auto key = e.GetString().ToStdString();
        auto iter = m_hms_panel->temp_hms_list.find(key);
        if (iter != m_hms_panel->temp_hms_list.end()) {
            m_hms_panel->temp_hms_list[key].set_read();
        }

        update_hms_tag();
        e.Skip();
        });
}

MonitorPanel::~MonitorPanel()
{
    m_side_tools->get_panel()->Disconnect(wxEVT_LEFT_DOWN, wxMouseEventHandler(MonitorPanel::on_printer_clicked), NULL, this);

    if (m_refresh_timer)
        m_refresh_timer->Stop();
    delete m_refresh_timer;
}

void MonitorPanel::init_bitmap()
{
    m_signal_strong_img = create_scaled_bitmap("monitor_signal_strong", nullptr, 24);
    m_signal_middle_img = create_scaled_bitmap("monitor_signal_middle", nullptr, 24);
    m_signal_weak_img = create_scaled_bitmap("monitor_signal_weak", nullptr, 24);
    m_signal_no_img   = create_scaled_bitmap("monitor_signal_no", nullptr, 24);
    m_printer_img = create_scaled_bitmap("monitor_printer", nullptr, 26);
    m_arrow_img = create_scaled_bitmap("monitor_arrow",nullptr, 14);
}

void MonitorPanel::init_timer()
{
    m_refresh_timer = new wxTimer();
    m_refresh_timer->SetOwner(this);
    m_refresh_timer->Start(REFRESH_INTERVAL);
    if (update_flag) { update_all();}
}

void MonitorPanel::init_tabpanel()
{
    m_side_tools = new SideTools(this, wxID_ANY);
    wxBoxSizer* sizer_side_tools = new wxBoxSizer(wxVERTICAL);
    sizer_side_tools->Add(m_side_tools, 1, wxEXPAND, 0);
    m_tabpanel             = new Tabbook(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, sizer_side_tools, wxNB_LEFT | wxTAB_TRAVERSAL | wxNB_NOPAGETHEME);
    m_side_tools->set_table_panel(m_tabpanel);
    m_tabpanel->SetBackgroundColour(wxColour("#FEFFFF"));
    m_tabpanel->Bind(wxEVT_BOOKCTRL_PAGE_CHANGED, [this](wxBookCtrlEvent& e) {
        auto page = m_tabpanel->GetCurrentPage();
        if (page == m_media_file_panel) {
            auto title = m_tabpanel->GetPageText(m_tabpanel->GetSelection());
            m_media_file_panel->SwitchStorage(title == _L("Storage"));
        }
        // The first page is selected while the panel is built off screen.
        if (page->IsShownOnScreen())
            page->SetFocus();
        update_all();
        }, m_tabpanel->GetId());

    m_status_info_panel = new StatusPanel(m_tabpanel);
    // Queued before the page is added, since adding it selects it and runs the handler above,
    // where built() must already be false.
    add_build_steps_of(*m_status_info_panel);
    m_tabpanel->AddPage(m_status_info_panel, _L("Status"), true);
    add_build_step([this] {
        m_media_file_panel = new MediaFilePanel(m_tabpanel);
        m_tabpanel->AddPage(m_media_file_panel, _L("Storage"), false);
    });
    add_build_step([this] {
        m_upgrade_panel = new UpgradePanel(m_tabpanel);
        m_tabpanel->AddPage(m_upgrade_panel, _L_CONTEXT(L_CONTEXT("Update", "Firmware"), "Firmware"), false);
    });
    add_build_step([this] {
        m_hms_panel = new HMSPanel(m_tabpanel);
        m_tabpanel->AddPage(m_hms_panel, _L("Assistant(HMS)"), false);

        std::string network_ver = Slic3r::NetworkAgent::get_version();
        if (!network_ver.empty()) {
            m_tabpanel->SetFooterText(wxString::Format(_L("Network plug-in v%s"), network_ver));
        }

        show_status((int)MonitorStatus::MONITOR_NO_PRINTER);
    });
}

void MonitorPanel::set_default()
{
    obj = nullptr;
    last_conn_type = "undefined";

    /* reset status panel*/
    m_status_info_panel->set_default();

    /* reset side tool*/
    //m_bitmap_wifi_signal->SetBitmap(wxNullBitmap);
}

wxWindow* MonitorPanel::create_side_tools()
{
    //TEST function
    //m_bitmap_wifi_signal->Connect(wxEVT_LEFT_DCLICK, wxMouseEventHandler(MonitorPanel::on_update_all), NULL, this);

    wxBoxSizer* sizer = new wxBoxSizer(wxVERTICAL);
    auto        panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(0, FromDIP(50)));
    panel->SetBackgroundColour(wxColour(135,206,250));
    panel->SetSizer(sizer);
    sizer->Layout();
    panel->Fit();
    return panel;
}

void MonitorPanel::on_sys_color_changed()
{
    m_status_info_panel->on_sys_color_changed();
    m_upgrade_panel->on_sys_color_changed();
    m_media_file_panel->Rescale();
}

void MonitorPanel::msw_rescale()
{
    init_bitmap();

    /* side_tool rescale */
    m_side_tools->msw_rescale();
    m_tabpanel->Rescale();
    //m_status_add_machine_panel->msw_rescale();
    m_status_info_panel->msw_rescale();
    m_media_file_panel->Rescale();
    m_upgrade_panel->msw_rescale();
    m_hms_panel->msw_rescale();

    Layout();
    Refresh();
}

void MonitorPanel::select_machine(std::string machine_sn)
{
    BOOST_LOG_TRIVIAL(trace) << "Orca diagnostic: MonitorPanel::select_machine queueing machine_sn=" << machine_sn;
    wxCommandEvent *event = new wxCommandEvent(wxEVT_COMMAND_CHOICE_SELECTED);
    event->SetString(machine_sn);
    wxQueueEvent(this, event);
}


void MonitorPanel::on_timer(wxTimerEvent& event)
{
    // MediaPlayCtrl may yield the event loop while it joins its camera worker
    // during window teardown. Do not let a queued monitor refresh touch panels
    // that are already being destroyed.
    if (!wxGetApp().is_closing() && update_flag)
        update_printer_view();
}

void MonitorPanel::update_printer_view()
{
    const bool kobra = kobra_s1_max_preset_selected();
    const bool changed = m_kobra_cloud_panel->Show(kobra);
    m_tabpanel->Show(!kobra);
    static_cast<KobraCloudPanel*>(m_kobra_cloud_panel)->update_dashboard(kobra);
    if (changed)
        Layout();
    if (!kobra)
        update_all();
}

void MonitorPanel::on_select_printer(wxCommandEvent& event)
{
    Slic3r::DeviceManager* dev = Slic3r::GUI::wxGetApp().getDeviceManager();
    const std::string requested_dev_id = event.GetString().ToStdString();
    BOOST_LOG_TRIVIAL(trace) << "Orca diagnostic: MonitorPanel::on_select_printer requested_dev_id="
                            << requested_dev_id << " device_manager=" << (dev ? "set" : "null");
    if (!dev) return;

    if ( dev->get_selected_machine() && (dev->get_selected_machine()->get_dev_id() != event.GetString().ToStdString()) && m_hms_panel) {
        m_hms_panel->clear_hms_tag();
    }

    const bool selected = dev->set_selected_machine(requested_dev_id);
    BOOST_LOG_TRIVIAL(trace) << "Orca diagnostic: MonitorPanel::on_select_printer set_selected_machine result="
                            << selected << " selected_dev_id="
                            << (dev->get_selected_machine() ? dev->get_selected_machine()->get_dev_id() : "<null>");
    if (!selected)
        return;

    set_default();
    update_all();

    on_machine_selected(dev->get_selected_machine());

    Layout();
}

void MonitorPanel::on_machine_selected(MachineObject* obj)
{
    if (obj == nullptr)
        return;
    obj->last_cali_version = -1;
    obj->reset_pa_cali_history_result();
    obj->reset_pa_cali_result();
    Sidebar& sidebar = GUI::wxGetApp().sidebar();
    sidebar.update_sync_status(obj);
    sidebar.set_need_auto_sync_after_connect_printer(sidebar.need_auto_sync_extruder_list_after_connect_priner(obj));
}

void MonitorPanel::on_printer_clicked(wxMouseEvent &event)
{
    auto mouse_pos = ClientToScreen(event.GetPosition());
    wxPoint rect = m_side_tools->ClientToScreen(wxPoint(0, 0));

    if (!m_side_tools->is_in_interval()) {
        wxPoint pos = m_side_tools->ClientToScreen(wxPoint(0, 0));
        pos.y += m_side_tools->GetRect().height;
        //pos.x = pos.x < 0? 0:pos.x;
        m_select_machine.Move(pos);

#ifdef __linux__
        m_select_machine.SetSize(wxSize(m_side_tools->GetSize().x, -1));
        m_select_machine.SetMaxSize(wxSize(m_side_tools->GetSize().x, -1));
        m_select_machine.SetMinSize(wxSize(m_side_tools->GetSize().x, -1));
#endif

        m_select_machine.Popup();
    }
}

void MonitorPanel::on_size(wxSizeEvent &event)
{
    Layout();
    //event.Skip();
    //Refresh();
}

void MonitorPanel::update_all()
{
    // Every page exists once the last build step has run.
    if (!built())
        return;

    NetworkAgent* m_agent = wxGetApp().getAgent();
    Slic3r::DeviceManager* dev = Slic3r::GUI::wxGetApp().getDeviceManager();
    if (!dev) return;
    obj = dev->get_selected_machine();

    if (!obj) {
        show_status((int)MONITOR_NO_PRINTER);
        m_hms_panel->clear_hms_tag();
        m_tabpanel->GetBtnsListCtrl()->showNewTag(3, false);
        if (m_status_info_panel->IsShown()) {
            m_status_info_panel->m_media_play_ctrl->SetMachineObject(obj);
            m_status_info_panel->update(obj);
        }
        return;
    }

    if (obj->connection_type() != last_conn_type) { last_conn_type = obj->connection_type(); }

    m_side_tools->update_status(obj);

    if (obj->is_connecting()) {
        show_status(MONITOR_CONNECTING);
        return;
    } else if (!obj->is_connected()) {
        int server_status = 0;
        // only disconnected server in cloud mode
        if (obj->connection_type() != "lan") {
            if (m_agent) {
                server_status = m_agent->is_server_connected(wxGetApp().get_printer_cloud_provider()) ? 0 : (int)MONITOR_DISCONNECTED_SERVER;
            }
        }
        show_status((int) MONITOR_DISCONNECTED + server_status);
        return;
    }

    show_status(MONITOR_NORMAL);

    auto current_page = m_tabpanel->GetCurrentPage();
    if (current_page == m_status_info_panel) {
        if (m_status_info_panel->IsShown()) {
            m_status_info_panel->obj = obj;
            m_status_info_panel->m_media_play_ctrl->SetMachineObject(obj);
            m_status_info_panel->update(obj);
        }
    } else if (current_page == m_upgrade_panel) {
        m_upgrade_panel->update(obj);
    } else if (current_page == m_media_file_panel) {
        m_media_file_panel->UpdateByObj(obj);
    }

    if (current_page == m_hms_panel || (obj->GetHMS()->GetHMSItems().size() != m_hms_panel->temp_hms_list.size())) {
        m_hms_panel->update(obj);
    }

    update_hms_tag();
}

void MonitorPanel::update_hms_tag()
{
    for (auto hmsitem : m_hms_panel->temp_hms_list) {

        if (!obj) { break;}

        const wxString &msg = wxGetApp().get_hms_query()->query_hms_msg(obj->get_dev_id(), hmsitem.second.get_long_error_code());
        if (msg.empty()){ continue;} /*STUDIO-10363 it's hidden message*/

        if (!hmsitem.second.has_read()) {
            //show HMS new tag
            m_tabpanel->GetBtnsListCtrl()->showNewTag(3, true);
            return;
        }
    }

    m_tabpanel->GetBtnsListCtrl()->showNewTag(3, false);
}

bool MonitorPanel::Show(bool show)
{
    NetworkAgent* m_agent = wxGetApp().getAgent();
    DeviceManager* dev = Slic3r::GUI::wxGetApp().getDeviceManager();
    if (show) {
#ifdef __APPLE__
        wxGetApp().mainframe->SetMinSize(wxGetApp().plater()->GetMinSize());
#endif
        start_update();
        update_network_version_footer();

        m_refresh_timer->Stop();
        m_refresh_timer->SetOwner(this);
        m_refresh_timer->Start(REFRESH_INTERVAL);
        // Mounting the plugin changes the notebook's tab list. Wait until the
        // notebook finishes selecting Device before changing its other tabs.
        CallAfter([this] {
            if (!wxGetApp().is_closing() && update_flag && IsShownOnScreen())
                update_printer_view();
        });

        if (dev) {
            //set a default machine when obj is null
            obj = dev->get_selected_machine();
            if (obj == nullptr) {
                dev->load_last_machine();
            } else {
                obj->reset_update_time();
            }
        }
    } else {
        stop_update();
        m_refresh_timer->Stop();
    }
    return wxPanel::Show(show);
}

void MonitorPanel::show_status(int status)
{
    if (!built()) return;
    if (last_status == status)return;
    if ((last_status & (int)MonitorStatus::MONITOR_CONNECTING) != 0) {
        NetworkAgent* agent = wxGetApp().getAgent();
        json j;
        j["dev_id"] = obj ? obj->get_dev_id() : "obj_nullptr";
        if ((status & (int)MonitorStatus::MONITOR_DISCONNECTED) != 0) {
            j["result"] = "failed";
        }
        else if ((status & (int)MonitorStatus::MONITOR_NORMAL) != 0) {
            j["result"] = "success";
        }
    }
    last_status = status;

    BOOST_LOG_TRIVIAL(info) << "monitor: show_status = " << status;

    //Freeze();
    // update panels
    if (m_side_tools) { m_side_tools->show_status(status); };
    m_status_info_panel->show_status(status);
    m_hms_panel->show_status(status);
    m_upgrade_panel->show_status(status);

    if ((status & (int)MonitorStatus::MONITOR_NO_PRINTER) != 0) {
        set_default();
        m_tabpanel->Layout();
    } else if (((status & (int)MonitorStatus::MONITOR_NORMAL) != 0)
        || ((status & (int)MonitorStatus::MONITOR_DISCONNECTED) != 0)
        || ((status & (int) MonitorStatus::MONITOR_DISCONNECTED_SERVER) != 0)
        || ((status & (int)MonitorStatus::MONITOR_CONNECTING) != 0) )
    {

        if (((status & (int) MonitorStatus::MONITOR_DISCONNECTED) != 0)
            || ((status & (int) MonitorStatus::MONITOR_DISCONNECTED_SERVER) != 0)
            || ((status & (int)MonitorStatus::MONITOR_CONNECTING) != 0))
        {
            set_default();
        }
        m_tabpanel->Layout();
    }
    Layout();
    //Thaw();
}

std::string MonitorPanel::get_string_from_tab(PrinterTab tab)
{
    switch (tab) {
    case PT_STATUS :
        return "status";
    case PT_MEDIA:
        return "sd_card";
    case PT_UPDATE:
        return "update";
    case PT_HMS:
        return "HMS";
    case PT_DEBUG:
        return "debug";
    default:
        return "";
    }
    return "";
}

void MonitorPanel::jump_to_HMS()
{
    if (!this->IsShown())
        return;
    auto page = m_tabpanel->GetCurrentPage();
    if (page && page != m_hms_panel)
        m_tabpanel->SetSelection(PT_HMS);
}

void MonitorPanel::jump_to_Upgrade()
{
    if (this->IsShown()) {
        auto page = m_tabpanel->GetCurrentPage();
        if (page && page != m_upgrade_panel) {
            m_tabpanel->SetSelection(PT_UPDATE);
        }
    }
}

void MonitorPanel::jump_to_LiveView()
{
    if (!this->IsShown()) { return; }

    auto page = m_tabpanel->GetCurrentPage();
    if (page && page != m_hms_panel)
    {
        m_tabpanel->SetSelection(PT_STATUS);
    }

    m_status_info_panel->get_media_play_ctrl()->jump_to_play();
}

void MonitorPanel::jump_to_Rack()
{
    if (!this->IsShown()) {
        return;
    }

    auto page = m_tabpanel->GetCurrentPage();
    if (page && page != m_status_info_panel) {
        m_tabpanel->SetSelection(PT_STATUS);
    }

    m_status_info_panel->jump_to_Rack();
}

void MonitorPanel::update_network_version_footer()
{
    std::string binary_version = Slic3r::NetworkAgent::get_version();
    if (binary_version.empty())
        return;

    std::string configured_version = wxGetApp().app_config->get_network_plugin_version();
    std::string suffix = extract_suffix(configured_version);
    std::string configured_base = extract_base_version(configured_version);

    wxString footer_text;
    if (!suffix.empty() && configured_base == binary_version) {
        footer_text = wxString::Format(_L("Network plug-in v%s (%s)"), binary_version, suffix);
    } else {
        footer_text = wxString::Format(_L("Network plug-in v%s"), binary_version);
    }

    m_tabpanel->SetFooterText(footer_text);
}

} // GUI
} // Slic3r
