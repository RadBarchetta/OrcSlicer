#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/FilamentTracker.hpp"
#include "slic3r/Utils/FilamentInventory.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;
using Catch::Approx;
using nlohmann::json;

TEST_CASE("The slots of the ACE are read from the Kobra details", "[FilamentTracker]")
{
    const auto update = parse_kobra_filament_update(json::parse(R"({
        "type": "schnitt_device_result", "status": "ok", "transport": "cloud", "printer_id": 7,
        "material_boxes": [{"index": 1, "loaded_slot": 2, "slots": [
            {"index": 0, "material": "PETG", "color": [0, 128, 255]},
            {"index": 2, "material": "", "color": null}]}]})"));
    REQUIRE(update.slots);
    REQUIRE(update.slots->size() == 3);
    CHECK(update.slots->at(0).id == "1:0");
    CHECK(update.slots->at(0).type == "PETG");
    CHECK(update.slots->at(0).color == "#0080FF");
    CHECK(update.slots->at(1).id == "1:2");
    CHECK(update.slots->at(1).color.empty());
    CHECK(update.slots->at(2).id == "255:0"); // The rack
    CHECK_FALSE(update.has_rack);
    CHECK(update.loaded_slot == "1:2");
    CHECK(update.cloud_printer == 7);
}

TEST_CASE("A Kobra without an ACE uses the spool holder", "[FilamentTracker]")
{
    const auto update = parse_kobra_filament_update(json::parse(R"({
        "type": "schnitt_device_result", "status": "ok", "material_boxes": [], "rack": {"type": "PLA", "color": [255, 0, 0]}})"));
    REQUIRE(update.slots);
    REQUIRE(update.slots->size() == 1);
    CHECK(update.slots->front().id == "255:0");
    CHECK(update.slots->front().type == "PLA");
    CHECK(update.loaded_slot == "255:0");
}

TEST_CASE("The plan of a print sent to the Kobra names its slots", "[FilamentTracker]")
{
    const auto update = parse_kobra_filament_update(json::parse(R"({
        "type": "orc_print_started", "file": "part.gcode",
        "filaments": [{"slot": 5, "grams": 12.5, "meters": 4.2}, {"slot": -1, "grams": 3}]})"));
    REQUIRE(update.started);
    REQUIRE(update.started->size() == 2);
    CHECK(update.started_file == "part.gcode");
    CHECK(update.started->at(0).slot == "1:1");
    CHECK(update.started->at(0).grams == Approx(12.5));
    CHECK(update.started->at(0).meters == Approx(4.2));
    CHECK(update.started->at(1).slot == "255:0");
}

TEST_CASE("Kobra print progress counts only while it prints", "[FilamentTracker]")
{
    json message = json::parse(R"({
        "type": "status", "transport": "lan", "login": true, "printer": {"online": true}, "job": {"active": true},
        "print": {"file": "part.gcode", "activity": "Printing", "progress": 40, "filament_mm": 1500}})");
    auto update = parse_kobra_filament_update(message);
    REQUIRE(update.report);
    CHECK(update.report->active);
    CHECK(update.report->key == "lan:part.gcode");
    CHECK(update.report->fraction == Approx(0.4));
    CHECK(update.report->filament_mm == Approx(1500));

    // Leveling and heating report a progress of their own.
    message["print"]["activity"] = "Leveling";
    CHECK(parse_kobra_filament_update(message).report->fraction < 0);

    // A lost connection says nothing about the print.
    message["printer"]["online"] = false;
    CHECK_FALSE(parse_kobra_filament_update(message).report);
}

TEST_CASE("A slot that the Kobra is changing is recognized", "[FilamentTracker]")
{
    json message = json::parse(R"({"type": "orc_slot", "state": "changing", "rack": false, "box": 1, "slot": 3, "material": "PA6-CF", "color": [1, 2, 255]})");
    auto update  = parse_kobra_filament_update(message);
    CHECK(update.slot_state == "changing");
    CHECK(update.slot.id == "1:3");
    CHECK(update.slot.type == "PA6-CF");
    CHECK(update.slot.color == "#0102FF");
    message["rack"] = true;
    CHECK(parse_kobra_filament_update(message).slot.id == "255:0");
}

TEST_CASE("Materials go by the names that the ACE knows", "[FilamentTracker]")
{
    const auto named = [](const char* type, const char* preset = "", const char* chosen = "") {
        FilamentMaterial material;
        material.type     = type;
        material.preset   = preset;
        material.ace_type = chosen;
        return kobra_material_type(material);
    };
    CHECK(named("PLA +") == "PLA+");
    CHECK(named("petg-cf") == "PETG-CF");
    CHECK(named("PC-GF") == "PC-GF");
    CHECK(named("PA6") == "PA");
    CHECK(named("PA6-GF") == "PA");
    CHECK(named("PA12-CF") == "PA6-CF");
    CHECK(named("PAHT-CF") == "PAHT-CF");
    CHECK(named("TPU 85A") == "TPU");
    CHECK(named("PLA Wood") == "PLA");
    CHECK(named("PCTG").empty());
    CHECK(named("PLA", "Anycubic PLA Silk") == "PLA Silk");
    CHECK(named("PA6", "Anycubic PA6-CF @Anycubic Kobra S1 Max 0.4 nozzle") == "PA6-CF");
    CHECK(named("PLA", "PolyLite PLA") == "PLA");
    CHECK(named("PCTG", "", "PETG") == "PETG");
}

TEST_CASE("A filament preset says what the filament is like", "[FilamentTracker]")
{
    DynamicPrintConfig config;
    config.set_key_value("filament_type", new ConfigOptionStrings{"PETG"});
    config.set_key_value("filament_density", new ConfigOptionFloats{1.27});
    config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75});
    config.set_key_value("nozzle_temperature_range_low", new ConfigOptionInts{220});
    config.set_key_value("nozzle_temperature_range_high", new ConfigOptionInts{260});
    config.set_key_value("cool_plate_temp", new ConfigOptionInts{0}); // Can't be used
    config.set_key_value("hot_plate_temp", new ConfigOptionInts{75});
    config.set_key_value("textured_plate_temp_initial_layer", new ConfigOptionInts{80});
    const FilamentProfile profile = filament_profile(config);
    CHECK(profile.type == "PETG");
    CHECK(profile.density == Approx(1.27));
    CHECK(profile.diameter == Approx(1.75));
    CHECK(profile.nozzle_low == 220);
    CHECK(profile.nozzle_high == 260);
    CHECK(profile.bed_low == 75);
    CHECK(profile.bed_high == 80);
    CHECK(filament_profile(DynamicPrintConfig()).bed_high == 0);
}

TEST_CASE("A Bambu slot gets the closest preset", "[FilamentTracker]")
{
    const std::vector<AmsPreset> presets = {{"Bambu PLA Basic", "PLA"}, {"Bambu PA6-GF", "PA6-GF"}, {"Generic PLA Silk", "PLA"}, {"Generic PLA", "PLA"},
                                            {"PolyLite PLA", "PLA"},    {"Generic PA", "PA"},      {"Generic PETG", "PETG"}};
    const auto chosen = [&](const char* maker, const char* name, const char* type, const char* preset = "") {
        FilamentMaterial material;
        material.manufacturer = maker;
        material.name         = name;
        material.type         = type;
        material.preset       = preset;
        const int index       = choose_ams_preset(presets, material);
        return index < 0 ? std::string() : presets[index].alias;
    };
    CHECK(chosen("Polymaker", "PolyLite PLA Teal", "PLA") == "PolyLite PLA");
    CHECK(chosen("Bambu Lab", "PLA Basic Blue", "PLA") == "Bambu PLA Basic");
    CHECK(chosen("eSUN", "Red", "PLA+") == "Generic PLA");
    CHECK(chosen("Polymaker", "PA6 GF Fiberon", "PA6") == "Generic PA");
    CHECK(chosen("Polymaker", "Fiberon", "PA6-GF") == "Bambu PA6-GF");
    CHECK(chosen("eSUN", "Red", "PLA", "Generic PLA Silk") == "Generic PLA Silk");
    // A preset of the other printer doesn't stand in the way.
    CHECK(chosen("eSUN", "Black", "PETG", "Anycubic PETG") == "Generic PETG");
    CHECK(chosen("eSUN", "Clear", "PCTG").empty());
}
