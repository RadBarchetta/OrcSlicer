#include <catch2/catch_test_macros.hpp>

#include <string>

#include <nlohmann/json.hpp>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/KobraFilamentSync.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;
using Status = KobraFilamentReport::Status;

TEST_CASE("Kobra filament report keeps every loaded ACE slot in place", "[KobraFilamentSync]")
{
    const auto report = parse_kobra_filament_report(nlohmann::json::parse(R"({
        "status": "ok", "name": "Kobra S1 Max", "boxes": [
            {"index": 0, "slots": [
                {"index": 0, "material": "PETG", "color": [0, 128, 255]},
                {"index": 1, "material": "", "color": [0, 0, 0]},
                {"index": 2, "material": null, "color": null},
                {"index": 3, "material": "PLA", "color": null}]},
            {"index": 1, "slots": [
                {"index": 0, "material": "ABS", "color": [255, 255, 255]},
                {"index": 1, "material": null, "color": null}]}]})"));

    REQUIRE(report.status == Status::Ok);
    CHECK(report.printer_name == "Kobra S1 Max");
    CHECK(report.ace_count == 2);
    CHECK(report.slot_count == 6);
    REQUIRE(report.trays.size() == 3);
    CHECK(report.trays[0].slot_index == 0);
    CHECK(report.trays[0].tray_type == "PETG");
    CHECK(report.trays[0].tray_color == "0080FF");
    CHECK(report.trays[1].slot_index == 3);
    CHECK(report.trays[1].tray_color == "CECECE");
    CHECK(report.trays[2].slot_index == 4);
    CHECK(report.trays[2].has_filament);
}

TEST_CASE("Kobra filament report separates failures from a printer without an ACE", "[KobraFilamentSync]")
{
    CHECK(parse_kobra_filament_report({{"status", "offline"}}).status == Status::Offline);
    CHECK(parse_kobra_filament_report({{"status", "select_kobra"}}).status == Status::NotSelected);
    CHECK(parse_kobra_filament_report({{"status", "something_new"}}).status == Status::Failed);
    CHECK(parse_kobra_filament_report({{"status", "ok"}}).status == Status::Failed);
    CHECK(parse_kobra_filament_report(nullptr).status == Status::Failed);

    const auto no_ace = parse_kobra_filament_report({{"status", "ok"}, {"boxes", nlohmann::json::array()}});
    CHECK(no_ace.status == Status::Ok);
    CHECK(no_ace.ace_count == 0);

    const auto malformed = parse_kobra_filament_report(nlohmann::json::parse(
        R"({"status": "ok", "boxes": [null, {"index": 9, "slots": []}, {"index": 0, "slots": [null, {"index": 7, "material": "PLA"}]}]})"));
    CHECK(malformed.status == Status::Ok);
    CHECK(malformed.trays.empty());
}

TEST_CASE("Kobra materials resolve to the printer's own Anycubic preset", "[KobraFilamentSync]")
{
    PresetCollection filaments(Preset::TYPE_FILAMENT, Preset::filament_options(),
                               static_cast<const PrintRegionConfig&>(FullPrintConfig::defaults()));
    const auto add = [&filaments](const std::string& name, const std::string& type, const std::string& id, bool compatible = true) {
        DynamicPrintConfig config(filaments.default_preset().config);
        config.option<ConfigOptionStrings>("filament_type", true)->values = {type};
        filaments.load_preset(std::string(), name, config, /*select=*/false);
        Preset* preset        = filaments.find_preset(name);
        preset->alias         = name.substr(0, name.find(" @"));
        preset->filament_id   = id;
        preset->is_system     = true;
        preset->is_visible    = true;
        preset->is_compatible = compatible;
    };
    add("Acme PLA @Kobra", "PLA", "acme-pla");
    add("Anycubic PLA @Kobra 3", "PLA", "other-printer-pla", false);
    add("Anycubic PLA @Kobra", "PLA", "anycubic-pla");
    add("Anycubic PLA Silk @Kobra", "PLA", "anycubic-pla-silk");
    add("Acme PA-CF @Kobra", "PA-CF", "acme-pa-cf");

    CHECK(resolve_kobra_filament_id(filaments, "PLA") == "anycubic-pla");
    CHECK(resolve_kobra_filament_id(filaments, "PLA Silk") == "anycubic-pla-silk");
    CHECK(resolve_kobra_filament_id(filaments, "PLA SE") == "anycubic-pla");
    CHECK(resolve_kobra_filament_id(filaments, "PACF") == "acme-pa-cf");
}
