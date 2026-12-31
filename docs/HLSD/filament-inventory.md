# Filament inventory — High Level Design

## Purpose and scope

The **Filament** tab keeps the user's filament supply: the materials they buy, the spools they own, which spool
sits in which printer slot, and what each print used. It subtracts the usage of the Anycubic Kobra S1 Max and of
Bambu printers from the same list of spools.

Printers know little about a spool. An ACE stores a color and a material name, nothing else. The inventory
therefore belongs to Orc Slicer and is never sent to a printer. Only the color and the material of an assigned
spool are written to its slot, and only when the user leaves that option checked.

## Parts

- `Utils/FilamentInventory` holds the data and all rules about it. It has no GUI dependency.
- `GUI/FilamentTracker`, owned by the main window, translates printer reports into calls to the inventory and
  serves the page. It runs whether or not the tab was opened.
- `GUI/FilamentPanel` with `resources/web/filament/index.html` is the page. It sends commands and draws the state.
- `Utils/FilamentCatalog` searches the Open Filament Database, which fills in the form of a new material.

The data is in `filament_inventory.json` in the data folder. It is written atomically, and read again when another
window changed it. A file that can't be read is copied aside before a new one is started.

## Slots and printers

A slot is `<unit>:<slot>`, and the external spool holder is `255:0`, as on Bambu printers. A Bambu printer is
`device:<id>`. The Kobra is always `kobra`: the plugin serves one Kobra at a time and identifies it differently over
the LAN and the cloud, and one key keeps the spools assigned when the connection changes. Two Kobras would share it. The Kobra calls its external
holder the rack. It is always listed, because its spool can be tracked while an ACE is connected.

A spool is in one slot at a time. Assigning a spool that is in use is refused until it is removed from its slot, except
when its printer no longer has that slot, since the user could not clear it. Spools of one material are told apart by a
number, which stays with the spool because it may be written on it. It is shown only when a material has several spools.

An ACE and an AMS notice that the filament of a slot is gone and report it. The holder outside of them has no such
sensor: the printer keeps the last color and material. The user can therefore set the rack of the Kobra and the external
holder of a Bambu printer as empty. The inventory remembers what the printer reported at that moment, and shows the
holder as empty until a spool is assigned, it is set on the Device page, or the printer reports another filament. The
Kobra has no setting for an empty rack and keeps the old values on its own screen. A Bambu printer is told to reset its
holder, unless it is printing.

## Changing a slot on the printer

A printer accepts only names from its own list, so the inventory translates a material:

- The Kobra knows the names that Anycubic Slicer Next offers. A material uses the name chosen for it, else the name in
  its Anycubic preset, else its own type or the closest basic one. PA6-GF becomes PA. When nothing fits, the slot is not
  changed and the user is told why. The rack can only be changed while no ACE is connected. When
  the ACE is disconnected, the spool assigned to the rack is sent then, and the Device page shows it at once.
- A Bambu slot takes a filament preset of that printer: the one chosen for the material, else one that names the product,
  else the generic preset of its type. A spool with a Bambu RFID tag sets its slot itself and can't be changed.

Neither printer confirms a change directly. The Kobra never answers the request, and shows the new filament in a later
report. A change therefore counts as done when the printer reports it, and as failed when that takes too long. The slot
is marked as changing until then, on the Filament page and on the Device page, whichever of them started the change. The
plugin announces its changes to both with `orc_slot` messages. The assignment itself does not depend on the outcome.

## Counting usage

A print sent from Orc Slicer has a plan: the grams per filament from the slicer, with the slot of each filament. A
spool is charged its plan times the progress of the print, so a stopped print costs only what it used. Progress never
moves a charge backwards. A print that is stopped before its progress moves costs what the printer counted, and is in the
history even if that is nothing. When a spool is changed during a print, each spool pays for its own part.

A print started elsewhere has no plan. The Kobra reports a filament length, and Bambu Cloud the weight of the whole
print. Both are charged to the slot that is loaded at that time, so a multicolor print is approximate. A Bambu printer
in LAN mode reports neither, and the user enters the usage by hand.

Orc Slicer only counts while it is running. When a print ends unseen, the rest is estimated from its pace and marked
as an estimate. Usage of a slot without a spool stays in the history, where the user can choose the spool later. Every
history line can be corrected or deleted, and a spool can be set to a weighed amount. The empty spool weighs what the
material says, unless the spool has a weight of its own, because a refill can be put on any spool.

Printers are not reliable about when a job is over. One can seem idle during a print, or keep reporting a job after its
end. The inventory therefore remembers the last print of each printer. When the same job is reported again, it goes on
with that print, or ignores it if it was finished or the user changed its history entry. Readings that start over mean
that the file is printed again. A print that the printer reports before the slicer has announced it is counted by the
plan of the slicer, and a job that is still reported from before a new print is ignored until that one starts.

Amounts are kept in grams, and shown with their length. A print sent from Orc Slicer keeps the length that the slicer
calculated, and a print started elsewhere the one that the printer counted. Everything else is converted with the density
and diameter of the filament preset chosen for the material, because the slicer calculates with those.

The numbers of a material are for reference. They are used for the conversion only when no preset is chosen, or when the
preset is not in use. The material dialog marks each value that differs from the preset or is outside its temperature
range. A preset has no range for the bed, so the coolest and the hottest of its plates are taken.

## Filament sync

When the filaments of the ACE are synced to the project, the preset of the assigned spool is preferred over the
generic preset for its material, provided the printer still reports the same material.

## Material search

The Open Filament Database needs no account and is downloaded as one file, kept for seven days. 3D Filament Profiles
requires an account and limits lookups, so the page only links to it.
