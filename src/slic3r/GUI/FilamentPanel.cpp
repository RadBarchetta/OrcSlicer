#include "FilamentPanel.hpp"

#include <exception>
#include <memory>
#include <optional>
#include <string>

#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <wx/webview.h>
#include <wx/window.h>

#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Widgets/WebHosting.hpp"
#include "libslic3r/Utils.hpp"

namespace Slic3r { namespace GUI {

FilamentPanel::FilamentPanel(wxWindow* parent)
    : WebPanel(parent, web_hosting::orca_bridge_script())
    , m_listener(std::make_shared<FilamentTracker::Listener>([this](const nlohmann::json& message) {
        post_to_page(message.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace));
    }))
{
    browser()->Bind(wxEVT_WEBVIEW_NEWWINDOW, [](wxWebViewEvent& event) { event.Veto(); });
}

std::optional<std::string> FilamentPanel::page_html()
{
    std::string html;
    try {
        load_string_file(boost::filesystem::path(resources_dir()) / "web" / "filament" / "index.html", html);
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "The Filament page could not be loaded: " << error.what();
        return std::nullopt;
    }
    return html;
}

bool FilamentPanel::on_page_message(const std::string& kind, const nlohmann::json& data)
{
    if (kind != "message")
        return false;
    if (FilamentTracker* tracker = wxGetApp().mainframe ? wxGetApp().mainframe->filament_tracker() : nullptr) {
        tracker->set_page(m_listener);
        tracker->on_page_message(data);
    }
    return true;
}

}} // namespace Slic3r::GUI
