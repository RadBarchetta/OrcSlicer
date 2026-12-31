#include "PagesPluginCapability.hpp"
#include "PagesPluginCapabilityTrampoline.hpp"

#include "../../PluginFsUtils.hpp"
#include "../../PluginJsonPy.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/FilamentTracker.hpp"
#include "slic3r/GUI/KobraCloudPrintHost.hpp"
#include "slic3r/GUI/KobraFilamentSync.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/WebViewDialog.hpp"
#include <pybind11/eval.h>
#include <pybind11/pytypes.h>
#include <pybind11/cast.h>

#include <boost/log/trivial.hpp>
#include <memory>
#include <functional>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <pybind11/pybind11.h>

#include "slic3r/plugin/PythonPluginInterface.hpp"
#include <string>
#include <utility>

namespace py = pybind11;

namespace Slic3r {

bool dispatch_anycubic_device_message(const PluginCapabilityId& id, const pybind11::function& handler,
                                      const nlohmann::json& message)
{
    if (id.plugin_key != "anycubic_cloud_any" || id.name != "Anycubic Cloud" || !message.is_object())
        return false;
    const auto type = message.find("type");
    const bool device_message = type != message.end() &&
        (*type == "schnitt_device_info" || *type == "schnitt_device_light"
         || *type == "schnitt_device_fan" || *type == "schnitt_device_temperature"
         || *type == "schnitt_device_motion" || *type == "schnitt_device_ace"
         || *type == "schnitt_device_speed"
         || *type == "schnitt_filament_sync" || *type == "schnitt_anycubic_account");
    py::dict api = handler.attr("__func__").attr("__globals__");
    if (!device_message && api.contains("_orc_cloud_print_mapping"))
        return false;

    std::ifstream script(std::filesystem::u8path(resources_dir()) / "anycubic_cloud" / "device_controls.py");
    if (!script)
        return false;
    py::dict scope;
    scope["api"] = api;
    py::exec(py::str(std::string(std::istreambuf_iterator<char>(script), {})), scope);
    scope["install_cloud_print_mapping"]();
    if (!device_message)
        return false;
    scope["dispatch"](handler.attr("__self__"), json_to_py(message));
    return true;
}

void PagesPluginCapability::RegisterBindings(pybind11::module_& module)
{
    BOOST_LOG_TRIVIAL(debug) << "Registering orca.pages bindings";

    auto pages = module.def_submodule("pages", "Plugin page API");

    py::class_<PagesPluginCapability, PluginCapabilityInterface, PyPagesPluginCapabilityTrampoline,
               std::shared_ptr<PagesPluginCapability>>(pages, "PagesPluginCapabilityBase")
        .def(py::init<>())
        .def("get_type", &PagesPluginCapability::get_type)
        .def("get_ui", &PagesPluginCapability::get_ui)
        .def("get_icon", &PagesPluginCapability::get_icon)
        .def("on_message", &PagesPluginCapability::on_message)
        .def(
            "post_message",
            [](PagesPluginCapability& capability, py::object data) {
                capability.post_message(py_to_json(data).dump());
            },
            py::arg("data"), "Send a JSON-compatible value to the page's window.orca.onMessage handlers.");
}

void PagesPluginCapability::post_message(std::string message)
{
    const auto id = identity();
    if (id.plugin_key == "anycubic_cloud_any" && id.name == "Anycubic Cloud") {
        GUI::FilamentTracker::on_kobra_message(message);
        if (message.find("\"orc_print_started\"") != std::string::npos)
            return;
    }
    if (id.plugin_key == "anycubic_cloud_any" && id.name == "Anycubic Cloud" &&
        message.find("schnitt_print_target") != std::string::npos) {
        const auto target = nlohmann::json::parse(message, nullptr, false);
        if (target.is_object() && target.value("type", "") == "schnitt_print_target")
            GUI::set_kobra_lan_print_target(target.value("lan", false), target.value("host", ""));
        return;
    }
    if (id.plugin_key == "anycubic_cloud_any" && id.name == "Anycubic Cloud" &&
        message.find("schnitt_filament_slots") != std::string::npos) {
        const auto slots = nlohmann::json::parse(message, nullptr, false);
        if (slots.is_object() && slots.value("type", "") == "schnitt_filament_slots") {
            GUI::deliver_kobra_filament_report(slots);
            return;
        }
    }
    if (id.plugin_key == "anycubic_cloud_any" && id.name == "Anycubic Cloud" &&
        message.find("schnitt_anycubic_account_result") != std::string::npos) {
        const auto result = nlohmann::json::parse(message, nullptr, false);
        if (result.is_object() && result.value("type", "") == "schnitt_anycubic_account_result") {
            auto& app = GUI::wxGetApp();
            app.CallAfter([payload = result.dump(-1, ' ', true)] {
                if (auto* home = GUI::WebViewPanel::if_built())
                    home->RunScript(GUI::from_u8("SetAnycubicAccount(" + payload + ");"));
            });
        }
    }
    std::function<void(const std::string&)> sender;
    {
        std::lock_guard<std::mutex> lock(m_message_mutex);
        sender = m_message_sender;
    }

    if (sender)
        sender(message);
}

void PagesPluginCapability::set_message_sender(std::function<void(const std::string&)> sender)
{
    std::lock_guard<std::mutex> lock(m_message_mutex);
    m_message_sender = std::move(sender);
}

void PagesPluginCapability::clear_message_sender()
{
    std::lock_guard<std::mutex> lock(m_message_mutex);
    m_message_sender = nullptr;
}

} // namespace Slic3r
