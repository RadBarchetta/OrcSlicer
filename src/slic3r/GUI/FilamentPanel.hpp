#pragma once

#include <memory>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "FilamentTracker.hpp"
#include "WebPanel.hpp"

class wxWindow;

namespace Slic3r { namespace GUI {

// The Filament tab: the user's spools and materials, the spool in each printer slot, and the usage history. The page is
// resources/web/filament/index.html, and FilamentTracker answers it.
class FilamentPanel : public WebPanel
{
public:
    explicit FilamentPanel(wxWindow* parent);

protected:
    std::optional<std::string> page_html() override;
    bool                       on_page_message(const std::string& kind, const nlohmann::json& data) override;

private:
    std::shared_ptr<FilamentTracker::Listener> m_listener;
};

}} // namespace Slic3r::GUI
