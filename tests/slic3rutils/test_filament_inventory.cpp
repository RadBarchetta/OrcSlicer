#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cstdint>
#include <optional>
#include <string>

#include <boost/filesystem/operations.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include "slic3r/Utils/FilamentCatalog.hpp"
#include "slic3r/Utils/FilamentInventory.hpp"
#include "test_utils.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using json = nlohmann::json;

namespace {

const std::string KOBRA = "kobra";

struct Supply
{
    ScopedTemporaryFile file{".json"};
    FilamentInventory   inventory{file.string()};
    int                 material = 0;

    Supply()
    {
        run({{"command", "save_material"}, {"manufacturer", "Polymaker"}, {"name", "PolyLite"}, {"type", "PLA"}, {"color", "#112233"},
             {"density", 1.25}, {"diameter", 1.75}, {"net_weight", 1000}, {"spool_weight", 140}});
        material = inventory.state()["materials"][0]["id"];
        inventory.set_printer_slots(KOBRA, "Kobra S1 Max", {{"0:0", "ACE 1 · Slot 1", "PLA", "#112233"}, {"0:1", "ACE 1 · Slot 2", "", ""}});
    }

    void run(const json& command, std::int64_t now = 0) { REQUIRE(inventory.apply(command, now) == ""); }

    int add_spool(const char* slot = nullptr)
    {
        run({{"command", "save_spool"}, {"material", material}, {"initial", 1000}, {"remaining", 1000}});
        const int id = inventory.state()["spools"].back()["id"];
        if (slot)
            run({{"command", "assign"}, {"printer", KOBRA}, {"slot", slot}, {"spool", id}});
        return id;
    }

    double remaining(int id) const { return remaining(inventory, id); }
    static double remaining(const FilamentInventory& inventory, int id)
    {
        const json state = inventory.state();
        for (const json& spool : state["spools"])
            if (spool["id"] == id)
                return spool["remaining"];
        return -1;
    }

    void progress(double fraction, std::int64_t now)
    {
        PrintReport report;
        report.active   = true;
        report.key      = "lan:part.gcode";
        report.file     = "part.gcode";
        report.fraction = fraction;
        inventory.report_print(KOBRA, report, now);
    }
    void idle(std::int64_t now, bool finished = false)
    {
        PrintReport report;
        report.finished = finished;
        inventory.report_print(KOBRA, report, now);
    }
    json last_entry() const { return inventory.state()["history"].at(0); }
};

} // namespace

TEST_CASE("A print subtracts its filament from the assigned spools as it progresses", "[FilamentInventory]")
{
    Supply    supply;
    const int first = supply.add_spool("0:0"), second = supply.add_spool("0:1");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}, {"0:1", 40}}, 1000);
    CHECK_THAT(supply.remaining(first), WithinAbs(1000, 1e-6));

    supply.progress(0.25, 1100);
    CHECK_THAT(supply.remaining(first), WithinAbs(975, 1e-6));
    CHECK_THAT(supply.remaining(second), WithinAbs(990, 1e-6));

    // A lower reading does not give filament back.
    supply.progress(0.1, 1110);
    CHECK_THAT(supply.remaining(first), WithinAbs(975, 1e-6));

    supply.progress(0.99, 1200);
    supply.idle(1205);
    CHECK_THAT(supply.remaining(first), WithinAbs(900, 1e-6));
    CHECK_THAT(supply.remaining(second), WithinAbs(960, 1e-6));
    CHECK(supply.last_entry()["result"] == "finished");
    CHECK_FALSE(supply.last_entry()["estimated"]);
    CHECK_FALSE(supply.inventory.has_active_print(KOBRA));
}

TEST_CASE("A stopped print keeps only what it used", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1000);
    supply.progress(0.3, 1100);
    supply.idle(1110);
    CHECK_THAT(supply.remaining(spool), WithinAbs(970, 1e-6));
    CHECK(supply.last_entry()["result"] == "stopped");
}

TEST_CASE("A print that is stopped right after its start is in the history", "[FilamentInventory]")
{
    Supply    supply;
    const int first  = supply.add_spool("0:0");
    const int second = supply.add_spool("0:1");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 60, 20}, {"0:1", 30, 10}}, 1000);
    PrintReport report;
    report.active      = true;
    report.key         = "lan:part.gcode";
    report.file        = "part.gcode";
    report.loaded_slot = "0:1";

    SECTION("with what the printer counted before the progress moved")
    {
        report.filament_mm = 1000;
        supply.inventory.report_print(KOBRA, report, 1100);
        supply.idle(1130);
        REQUIRE(supply.inventory.state()["history"].size() == 1);
        CHECK(supply.last_entry()["result"] == "stopped");
        CHECK_THAT(supply.remaining(first), WithinAbs(1000, 1e-6));
        CHECK_THAT(supply.remaining(second), WithinAbs(997, 1e-6));
    }
    SECTION("when it used nothing")
    {
        supply.inventory.report_print(KOBRA, report, 1100);
        supply.idle(1130);
        REQUIRE(supply.inventory.state()["history"].size() == 1);
        CHECK(supply.last_entry()["result"] == "stopped");
        CHECK_THAT(supply.remaining(first), WithinAbs(1000, 1e-6));
    }
    SECTION("when the printer was never seen printing it")
    {
        PrintReport idle;
        idle.idle_since = 1020;
        for (std::int64_t time = 1050; time <= 1610; time += 20)
            supply.inventory.report_print(KOBRA, idle, time);
        REQUIRE(supply.inventory.state()["history"].size() == 1);
        CHECK(supply.last_entry()["result"] == "stopped");
        CHECK_THAT(supply.remaining(first), WithinAbs(1000, 1e-6));
    }
    SECTION("when the printer calls it something else")
    {
        report.file     = "job 7";
        report.key      = "cloud:7";
        report.fraction = 0.1;
        supply.inventory.report_print(KOBRA, report, 1100);
        supply.idle(1130);
        REQUIRE(supply.inventory.state()["history"].size() == 1);
        CHECK_THAT(supply.remaining(first), WithinAbs(994, 1e-6));
    }
}

TEST_CASE("The state of the previous job does not end a print that has yet to start", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1000);
    supply.idle(1010, true);
    CHECK(supply.inventory.has_active_print(KOBRA));
    CHECK_THAT(supply.remaining(spool), WithinAbs(1000, 1e-6));
}

TEST_CASE("A print that ended unseen is estimated from its pace", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 0);
    supply.progress(0.5, 1000);

    SECTION("long enough ago to have finished")
    {
        supply.idle(5000);
        CHECK_THAT(supply.remaining(spool), WithinAbs(900, 1e-6));
        CHECK(supply.last_entry()["result"] == "finished");
    }
    SECTION("too soon to have finished")
    {
        supply.idle(1400);
        CHECK_THAT(supply.remaining(spool), WithinAbs(930, 1e-6));
        CHECK(supply.last_entry()["result"] == "stopped");
    }
    CHECK(supply.last_entry()["estimated"]);
}

TEST_CASE("A print continues after a restart without charging twice", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1000);
    supply.progress(0.4, 1100);

    FilamentInventory reopened(supply.file.string());
    REQUIRE(reopened.has_active_print(KOBRA));
    PrintReport report;
    report.active   = true;
    report.key      = "lan:part.gcode";
    report.fraction = 0.6;
    reopened.report_print(KOBRA, report, 1200);
    CHECK_THAT(Supply::remaining(reopened, spool), WithinAbs(940, 1e-6));
}

TEST_CASE("Another job ends the one before it", "[FilamentInventory]")
{
    Supply      supply;
    const int   spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1000);
    supply.progress(0.5, 1100);
    PrintReport report;
    report.active   = true;
    report.fraction = 0.6;

    SECTION("unless only the connection names it differently")
    {
        report.key = GENERATE("cloud:42", "");
        supply.inventory.report_print(KOBRA, report, 1110);
        CHECK_THAT(supply.remaining(spool), WithinAbs(940, 1e-6));
    }
    SECTION("when the same connection reports another file")
    {
        report.key = "lan:other.gcode";
        supply.inventory.report_print(KOBRA, report, 5000);
        CHECK_THAT(supply.remaining(spool), WithinAbs(900, 1e-6));
        CHECK(supply.last_entry()["estimated"]);
    }
}

TEST_CASE("A job that is reported again after its end is not charged twice", "[FilamentInventory]")
{
    Supply      supply;
    const int   spool = supply.add_spool("0:0");
    PrintReport report;
    report.active      = true;
    report.key         = "lan:part.gcode";
    report.file        = "part.gcode";
    report.loaded_slot = "0:0";
    const auto history = [&] { return supply.inventory.state()["history"].size(); };
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100, 33}}, 1000);

    SECTION("when it was finished")
    {
        supply.progress(1, 1100);
        supply.idle(1130);
        report.fraction    = GENERATE(-1., 1.);
        report.filament_mm = GENERATE(-1., 33000.);
        if (GENERATE(false, true))
            report.key = "cloud:42";
        supply.inventory.report_print(KOBRA, report, 1200);
        supply.idle(1300);
        CHECK(history() == 1);
        CHECK_THAT(supply.remaining(spool), WithinAbs(900, 1e-6));
    }
    SECTION("when it was finished long ago")
    {
        report.fraction    = 1;
        report.filament_mm = 33000;
        supply.inventory.report_print(KOBRA, report, 1100);
        supply.idle(1130, true);
        if (GENERATE(false, true)) { // Saved by a version that did not remember the last print
            json saved;
            boost::nowide::ifstream(supply.file.string()) >> saved;
            saved.erase("ended");
            boost::nowide::ofstream(supply.file.string()) << saved;
        }
        FilamentInventory reopened(supply.file.string());
        report.fraction = GENERATE(-1., 0., 1.);
        reopened.report_print(KOBRA, report, 50000);
        reopened.report_print(KOBRA, PrintReport(), 50060);
        CHECK(reopened.state()["history"].size() == 1);
        CHECK_THAT(Supply::remaining(reopened, spool), WithinAbs(900, 1e-6));
    }
    SECTION("when the printer only seemed idle")
    {
        supply.progress(0.4, 1100);
        supply.idle(1130);
        CHECK(supply.last_entry()["result"] == "stopped");
        FilamentInventory reopened(supply.file.string()); // The app may be restarted in between
        report.fraction = 0.5;
        reopened.report_print(KOBRA, report, 1200);
        report.fraction = 1;
        reopened.report_print(KOBRA, report, 1300);
        reopened.report_print(KOBRA, PrintReport(), 1310);
        REQUIRE(reopened.state()["history"].size() == 1);
        CHECK(reopened.state()["history"][0]["result"] == "finished");
        CHECK_THAT(Supply::remaining(reopened, spool), WithinAbs(900, 1e-6));
    }
    SECTION("nor changed when the user corrected or deleted the entry")
    {
        supply.progress(0.4, 1100);
        supply.idle(1130);
        const json    entry   = supply.last_entry()["id"];
        const bool    deleted = GENERATE(false, true);
        const json    command = deleted ? json{{"command", "delete_usage"}, {"entry", entry}, {"line", 0}, {"refund", true}} :
                                          json{{"command", "edit_usage"}, {"entry", entry}, {"line", 0}, {"grams", 0}};
        supply.run(command);
        supply.progress(0.5, 1200);
        supply.idle(1210);
        CHECK(history() == (deleted ? 0 : 1));
        CHECK_THAT(supply.remaining(spool), WithinAbs(1000, 1e-6));
    }
    SECTION("but printing the same file again is")
    {
        supply.progress(1, 1100);
        supply.idle(1130);
        report.fraction = 0.01;
        report.filament_mm = 100;
        supply.inventory.report_print(KOBRA, report, 1200);
        report.fraction = 1;
        report.filament_mm = 10000;
        supply.inventory.report_print(KOBRA, report, 1900);
        supply.idle(1910);
        CHECK(history() == 2);
        CHECK_THAT(supply.remaining(spool), WithinAbs(900 - 30.066, 0.01));
    }
}

TEST_CASE("A print that the printer reports before the slicer counts once", "[FilamentInventory]")
{
    Supply      supply;
    const int   spool = supply.add_spool("0:0");
    PrintReport report;
    report.active      = true;
    report.key         = "lan:part.gcode";
    report.file        = "part.gcode";
    report.filament_mm = 1000;
    report.loaded_slot = "0:0";
    supply.inventory.report_print(KOBRA, report, 1000);
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1010);
    CHECK_THAT(supply.remaining(spool), WithinAbs(1000, 1e-6));
    CHECK(supply.inventory.state()["history"].empty());
    supply.progress(1, 1100);
    supply.idle(1130);
    CHECK_THAT(supply.remaining(spool), WithinAbs(900, 1e-6));
}

TEST_CASE("A print that was just sent is not mistaken for the job before it", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "next.gcode", {{"0:0", 100}}, 1000);
    supply.progress(1, 1010); // Still part.gcode
    CHECK_THAT(supply.remaining(spool), WithinAbs(1000, 1e-6));
    PrintReport report;
    report.active   = true;
    report.key      = "lan:next.gcode";
    report.file     = "next.gcode";
    report.fraction = 0.1;
    supply.inventory.report_print(KOBRA, report, 1100);
    CHECK_THAT(supply.remaining(spool), WithinAbs(990, 1e-6));
    CHECK(supply.inventory.state()["history"].empty());
}

TEST_CASE("A history entry can be deleted", "[FilamentInventory]")
{
    Supply    supply;
    const int first = supply.add_spool("0:0"), second = supply.add_spool("0:1");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}, {"0:1", 40}}, 1000);
    supply.progress(1, 1100);
    supply.idle(1110);
    const json entry = supply.last_entry()["id"];
    supply.run({{"command", "delete_usage"}, {"entry", entry}, {"line", 0}, {"refund", true}});
    CHECK_THAT(supply.remaining(first), WithinAbs(1000, 1e-6));
    REQUIRE(supply.last_entry()["lines"].size() == 1);
    supply.run({{"command", "delete_usage"}, {"entry", entry}, {"line", 0}, {"refund", false}});
    CHECK_THAT(supply.remaining(second), WithinAbs(960, 1e-6));
    CHECK(supply.inventory.state()["history"].empty());
    CHECK(supply.inventory.apply({{"command", "delete_usage"}, {"entry", entry}, {"line", 0}}, 0) != "");
}

TEST_CASE("Swapping the spool during a print charges each spool for its part", "[FilamentInventory]")
{
    Supply    supply;
    const int first = supply.add_spool("0:0"), second = supply.add_spool();
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1000);
    supply.progress(0.25, 1100);
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", second}});
    supply.progress(1, 1200);
    supply.idle(1201);
    CHECK_THAT(supply.remaining(first), WithinAbs(975, 1e-6));
    CHECK_THAT(supply.remaining(second), WithinAbs(925, 1e-6));
}

TEST_CASE("Usage without a spool can be charged to one later", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool();
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 100}}, 1000);
    supply.progress(0.5, 1100);

    SECTION("by assigning it during the print")
    {
        supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", spool}});
        CHECK_THAT(supply.remaining(spool), WithinAbs(950, 1e-6));
    }
    SECTION("from the history")
    {
        supply.idle(1110);
        CHECK(supply.last_entry()["lines"][0]["spool"] == 0);
        supply.run({{"command", "edit_usage"}, {"entry", supply.last_entry()["id"]}, {"line", 0}, {"spool", spool}});
        CHECK_THAT(supply.remaining(spool), WithinAbs(950, 1e-6));
        // Correcting the amount to nothing is a full refund.
        supply.run({{"command", "edit_usage"}, {"entry", supply.last_entry()["id"]}, {"line", 0}, {"grams", 0}});
        CHECK_THAT(supply.remaining(spool), WithinAbs(1000, 1e-6));
    }
}

TEST_CASE("A print from elsewhere is charged by the printer's filament counter", "[FilamentInventory]")
{
    Supply      supply;
    const int   first = supply.add_spool("0:0"), second = supply.add_spool("0:1");
    PrintReport report;
    report.active      = true;
    report.key         = "lan:usb.gcode";
    report.file        = "usb.gcode";
    report.filament_mm = 10000;
    report.loaded_slot = "0:0";
    supply.inventory.report_print(KOBRA, report, 1000);
    report.filament_mm = 15000;
    report.loaded_slot = "0:1";
    supply.inventory.report_print(KOBRA, report, 1100);
    // 1 m of 1.75 mm filament is 2.405 cm3, and the material has 1.25 g/cm3.
    CHECK_THAT(supply.remaining(first), WithinAbs(1000 - 30.066, 0.01));
    CHECK_THAT(supply.remaining(second), WithinAbs(1000 - 15.033, 0.01));
}

TEST_CASE("A print from elsewhere is charged by weight when the printer knows it", "[FilamentInventory]")
{
    Supply      supply;
    const int   spool = supply.add_spool("0:0");
    PrintReport report;
    report.active      = true;
    report.loaded_slot = "0:0";
    for (const double grams : {5., 5.01, 12.}) {
        report.filament_g = grams;
        supply.inventory.report_print(KOBRA, report, 1000);
    }
    CHECK_THAT(supply.remaining(spool), WithinAbs(988, 1e-6));
}

TEST_CASE("A spool is in one slot at a time", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    REQUIRE(supply.inventory.material_in_slot(KOBRA, "0:0"));
    CHECK(supply.inventory.material_in_slot(KOBRA, "0:0")->manufacturer == "Polymaker");
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", 0}});
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:1"}, {"spool", spool}});
    CHECK_FALSE(supply.inventory.material_in_slot(KOBRA, "0:0"));
    CHECK(supply.inventory.material_in_slot(KOBRA, "0:1"));

    // What the printer reports about the slot does not change the assignment.
    supply.inventory.set_printer_slots(KOBRA, "Kobra S1 Max", {{"0:0", "", "PETG", "#FFFFFF"}, {"0:1", "", "PETG", "#FFFFFF"}});
    CHECK(supply.inventory.material_in_slot(KOBRA, "0:1"));

    supply.run({{"command", "delete_spool"}, {"id", spool}});
    CHECK_FALSE(supply.inventory.material_in_slot(KOBRA, "0:1"));
}

TEST_CASE("A slot can be set as empty", "[FilamentInventory]")
{
    Supply     supply;
    const int  spool     = supply.add_spool("0:0");
    const json set_empty = {{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", 0}, {"empty", true}};
    const auto report    = [&](const std::string& type, const std::string& color) {
        supply.inventory.set_printer_slots(KOBRA, "", {{"0:0", "ACE 1 · Slot 1", type, color}});
        return supply.inventory.is_set_empty(KOBRA, "0:0");
    };
    CHECK_FALSE(supply.inventory.is_set_empty(KOBRA, "0:0"));
    supply.run(set_empty);
    CHECK(supply.inventory.material_in_slot(KOBRA, "0:0") == nullptr);
    CHECK(FilamentInventory(supply.file.string()).is_set_empty(KOBRA, "0:0"));

    SECTION("It stays so while the printer reports the filament from before")
    {
        CHECK(report("PLA", "#112233"));
        supply.inventory.set_printer_slots(KOBRA, "", {{"255:0", "Rack", "", ""}});
        CHECK(report("PLA", "#112233"));
    }
    SECTION("Another filament ends it")
    {
        CHECK_FALSE(report("PLA", "#445566"));
        CHECK_FALSE(report("PLA", "#112233"));
    }
    SECTION("The same filament ends it once the printer reported none")
    {
        CHECK(report("", "#FFFFFF"));
        CHECK_FALSE(report("PLA", "#112233"));
    }
    SECTION("Assigning a spool ends it")
    {
        supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", spool}});
        CHECK_FALSE(supply.inventory.is_set_empty(KOBRA, "0:0"));
    }
    SECTION("Setting the slot on the printer ends it")
    {
        CHECK(supply.inventory.clear_set_empty(KOBRA, "0:0"));
        CHECK_FALSE(supply.inventory.clear_set_empty(KOBRA, "0:0"));
        CHECK_FALSE(report("PLA", "#112233"));
    }
}

TEST_CASE("A meter of filament weighs what its material says", "[FilamentInventory]")
{
    Supply supply;
    CHECK_THAT(supply.inventory.grams_per_meter(KOBRA, "0:0"), WithinAbs(2.98, 0.01)); // PLA of 1.75 mm
    supply.run({{"command", "save_material"}, {"name", "Thick"}, {"type", "PETG"}, {"color", "#000000"}, {"density", 1.27}, {"diameter", 2.85}});
    const int material = supply.inventory.state()["materials"].back()["id"];
    supply.run({{"command", "save_spool"}, {"material", material}, {"initial", 1000}, {"remaining", 1000}});
    const int spool = supply.inventory.state()["spools"].back()["id"];
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", spool}});
    CHECK_THAT(supply.inventory.grams_per_meter(KOBRA, "0:0"), WithinAbs(8.10, 0.01));
}

TEST_CASE("The profile of a material wins over its own numbers", "[FilamentInventory]")
{
    ScopedTemporaryFile file{".json"};
    FilamentInventory   inventory(file.string(), [](const std::string& preset) -> std::optional<FilamentProfile> {
        FilamentProfile profile;
        profile.density = 1.3;
        if (preset == "Heavy PLA")
            profile.diameter = 1.75;
        else if (preset != "No diameter")
            return std::nullopt;
        return profile;
    });
    const auto [preset, expected] = GENERATE(table<std::string, double>({{"Heavy PLA", 3.127}, {"No diameter", 8.293}, {"Unknown", 6.379}, {"", 6.379}}));
    REQUIRE(inventory.apply({{"command", "save_material"}, {"name", "PLA"}, {"type", "PLA"}, {"color", "#000000"}, {"density", 1.0}, {"diameter", 2.85},
                             {"preset", preset}}, 0) == "");
    const int material = inventory.state()["materials"][0]["id"];
    REQUIRE(inventory.apply({{"command", "save_spool"}, {"material", material}, {"initial", 1000}, {"remaining", 1000}}, 0) == "");
    const int spool = inventory.state()["spools"][0]["id"];
    inventory.set_printer_slots(KOBRA, "Kobra S1 Max", {{"0:0", "ACE 1, slot 1", "PLA", "#000000"}});
    REQUIRE(inventory.apply({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", spool}}, 0) == "");
    CHECK_THAT(inventory.grams_per_meter(KOBRA, "0:0"), WithinAbs(expected, 0.001));
}

TEST_CASE("A print keeps the length that the slicer calculated", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool("0:0");
    supply.inventory.start_print(KOBRA, "part.gcode", {{"0:0", 44.56, 14.25}}, 0);
    CHECK_THAT(supply.inventory.grams_per_meter(KOBRA, "0:0"), WithinAbs(44.56 / 14.25, 1e-6));
    supply.progress(0.5, 100);
    supply.progress(1, 200);
    supply.idle(210, true);

    json line = supply.last_entry()["lines"].at(0);
    CHECK_THAT(line["grams"].get<double>(), WithinAbs(44.56, 1e-6));
    CHECK_THAT(line["meters"].get<double>(), WithinAbs(14.25, 1e-6));
    CHECK_THAT(supply.remaining(spool), WithinAbs(1000 - 44.56, 1e-6));
    // The material counts again once the print is over.
    CHECK_THAT(supply.inventory.grams_per_meter(KOBRA, "0:0"), WithinAbs(3.007, 0.001));

    supply.run({{"command", "edit_usage"}, {"entry", supply.last_entry()["id"]}, {"line", 0}, {"grams", 22.28}});
    line = supply.last_entry()["lines"].at(0);
    CHECK_THAT(line["meters"].get<double>(), WithinAbs(7.125, 1e-6));
}

TEST_CASE("Weighing a spool subtracts the empty spool", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool();
    supply.run({{"command", "set_remaining"}, {"spool", spool}, {"gross", 540}});
    CHECK_THAT(supply.remaining(spool), WithinAbs(400, 1e-6));
    CHECK(supply.inventory.apply({{"command", "set_remaining"}, {"spool", spool}, {"gross", 100}}, 0) != "");
    CHECK_THAT(supply.remaining(spool), WithinAbs(400, 1e-6));
}

TEST_CASE("A refill can be on another spool than its material comes with", "[FilamentInventory]")
{
    Supply    supply;
    const int spool = supply.add_spool();
    supply.run({{"command", "set_remaining"}, {"spool", spool}, {"gross", 700}, {"spool_weight", 200}});
    CHECK_THAT(supply.remaining(spool), WithinAbs(500, 1e-6));
    supply.run({{"command", "set_remaining"}, {"spool", spool}, {"gross", 600}});
    CHECK_THAT(supply.remaining(spool), WithinAbs(400, 1e-6));

    // Back to the 140 g of the material, by taking its own weight away.
    supply.run({{"command", "save_spool"}, {"id", spool}, {"spool_weight", -1}});
    supply.run({{"command", "set_remaining"}, {"spool", spool}, {"gross", 540}});
    CHECK_THAT(supply.remaining(spool), WithinAbs(400, 1e-6));
}

TEST_CASE("A spool in use can't be assigned to a second slot", "[FilamentInventory]")
{
    Supply    supply;
    const int spool  = supply.add_spool("0:0");
    const json second = {{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:1"}, {"spool", spool}};
    CHECK(supply.inventory.apply(second, 0).find("in use") != std::string::npos);
    CHECK(supply.inventory.material_in_slot(KOBRA, "0:0"));
    CHECK_FALSE(supply.inventory.material_in_slot(KOBRA, "0:1"));

    // Assigning it to its own slot again changes nothing.
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", spool}});
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "0:0"}, {"spool", 0}});
    supply.run(second);
    CHECK(supply.inventory.material_in_slot(KOBRA, "0:1"));

    // A slot that the printer no longer has can't be cleared, so it must not hold the spool back.
    supply.inventory.set_printer_slots(KOBRA, "Kobra S1 Max", {{"255:0", "Rack", "", ""}});
    supply.run({{"command", "assign"}, {"printer", KOBRA}, {"slot", "255:0"}, {"spool", spool}});
    CHECK(supply.inventory.printer(KOBRA)->spools.size() == 1);
}

TEST_CASE("Spools are numbered for each material", "[FilamentInventory]")
{
    Supply     supply;
    const auto number = [&](int id) {
        const json state = supply.inventory.state();
        for (const json& spool : state["spools"])
            if (spool["id"] == id)
                return spool["number"].get<int>();
        return 0;
    };
    const int first = supply.add_spool(), second = supply.add_spool(), third = supply.add_spool();
    CHECK(number(first) == 1);
    CHECK(number(second) == 2);
    CHECK(number(third) == 3);
    supply.run({{"command", "delete_spool"}, {"id", second}});
    CHECK(number(third) == 3); // It may be written on the spool
    CHECK(number(supply.add_spool()) == 2);

    supply.run({{"command", "save_material"}, {"name", "Other"}, {"type", "PETG"}, {"color", "#000000"}});
    const int other = supply.inventory.state()["materials"].back()["id"];
    supply.run({{"command", "save_spool"}, {"material", other}, {"initial", 1000}, {"remaining", 1000}});
    const int alone = supply.inventory.state()["spools"].back()["id"];
    CHECK(number(alone) == 1);

    // The history names the number only where it tells spools apart.
    supply.run({{"command", "record_usage"}, {"spool", alone}, {"grams", 1}});
    CHECK(supply.inventory.state()["history"][0]["lines"][0]["spool_name"] == "Other");
    supply.run({{"command", "record_usage"}, {"spool", third}, {"grams", 1}});
    CHECK(supply.inventory.state()["history"][0]["lines"][0]["spool_name"] == "Polymaker PolyLite #3");
}

TEST_CASE("Invalid edits of the filament supply are refused", "[FilamentInventory]")
{
    Supply     supply;
    const int  spool    = supply.add_spool();
    const int  material = supply.material; // The generator copies what it uses, and a Supply can't be copied.
    const json before  = supply.inventory.state();
    const json command = GENERATE_COPY(json({{"command", "save_material"}, {"type", "PLA"}}),
                                       json({{"command", "save_material"}, {"name", "x"}, {"type", "PLA"}, {"color", "red"}}),
                                       json({{"command", "delete_material"}, {"id", material}}),
                                       json({{"command", "save_spool"}, {"material", 999}}),
                                       json({{"command", "save_spool"}, {"id", spool}, {"remaining", -1}}),
                                       json({{"command", "assign"}, {"printer", "other"}, {"slot", "0:0"}, {"spool", spool}}),
                                       json({{"command", "record_usage"}, {"spool", spool}, {"grams", "many"}}), json("nonsense"));
    CHECK(supply.inventory.apply(command, 0) != "");
    CHECK(supply.inventory.state() == before);
}

TEST_CASE("Changes from another window are kept", "[FilamentInventory]")
{
    Supply            supply;
    FilamentInventory other(supply.file.string());
    REQUIRE(other.apply({{"command", "save_spool"}, {"material", supply.material}}, 0) == "");
    supply.add_spool();
    CHECK(supply.inventory.state()["spools"].size() == 2);
}

TEST_CASE("An unreadable filament supply is set aside", "[FilamentInventory]")
{
    ScopedTemporaryFile file(".json");
    boost::nowide::ofstream(file.string()) << "{ not json";
    FilamentInventory inventory(file.string());
    CHECK(inventory.state()["error"] != "");
    const std::string backup = file.string() + ".damaged";
    CHECK(boost::filesystem::exists(backup));
    boost::filesystem::remove(backup);
}

TEST_CASE("The filament catalog finds products by any of their words", "[FilamentCatalog]")
{
    FilamentCatalog catalog;
    REQUIRE(catalog.parse(R"([
        {"id": "a", "manufacturer": "Polymaker", "name": "PolyLite Teal", "material": "PLA", "density": 1.17, "weight": 1000,
         "spool_weight": 140, "diameter": 1.75, "color_hex": "00AABB", "color_hexes": null, "extruder_temp": 210, "bed_temp": null},
        {"id": "b", "manufacturer": "Polymaker", "name": "PolyLite Teal", "material": "PETG", "density": 1.25, "weight": 1000,
         "spool_weight": null, "diameter": 2.85, "color_hex": null, "color_hexes": ["#112233FF", "445566"]},
        {"name": ""}, 7])"));

    const json pla = catalog.search("teal polymaker PLA", 10);
    REQUIRE(pla.size() == 1);
    CHECK(pla[0] == json({{"manufacturer", "Polymaker"}, {"name", "PolyLite Teal"}, {"type", "PLA"}, {"color", "#00AABB"},
                          {"density", 1.17}, {"diameter", 1.75}, {"net_weight", 1000}, {"spool_weight", 140}, {"nozzle_temp", 210}}));
    const json thick = catalog.search("2.85", 10);
    REQUIRE(thick.size() == 1);
    CHECK(thick[0]["color"] == "#112233");
    CHECK(catalog.search("polymaker", 1).size() == 1);
    CHECK(catalog.search("  ", 10).empty());

    // A failed download does not lose the catalog.
    CHECK_FALSE(catalog.parse("<html>Not found</html>"));
    CHECK_FALSE(catalog.empty());
}
