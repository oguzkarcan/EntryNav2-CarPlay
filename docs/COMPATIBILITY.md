# Is my car supported?

This project runs on one head unit: the **EntryNav2** (BMW calls it `HU_ENTRYNAV2`, the system calls itself EntryEvo). It is the entry-level iDrive unit BMW and MINI fitted from about 2017. If your car has it, CarPlay can be installed. If it has another unit, it cannot, whatever the year or the screen size.

This page helps you find out which unit you have, without a laptop first, and then with one.

```mermaid
flowchart TD
    A[Which head unit do I have?] --> B{Does a diagnostic app<br>or a coder show HU_ENTRYNAV2?}
    B -- yes --> OK[EntryNav2: supported]
    B -- I don't know --> C{Factory navigation?}
    C -- yes --> D{Map name ends in ...}
    D -- Way --> OK
    D -- Route --> NO1[First EntryNav: not supported]
    D -- Next, Evo or Live --> NO2[NBT, NBT Evo, MGU: not supported]
    C -- no --> E[Compare the menu with the pictures below,<br>then ask a coder or run the check]
    OK --> F{Is root SSH open on the unit?}
    F -- yes --> G[Run carplayd --compat, then install]
    F -- no --> H[It has to be opened first.<br>That is not covered here.]
```

## 1. What you need

- A BMW or MINI with the **EntryNav2** head unit.
- **Root SSH access** to the head unit. On many cars it is closed. Opening it is not covered by this project, and we do not discuss it in issues or discussions.
- An **ENET cable** (OBD to Ethernet) and a computer.
- An iPhone and its cable. Wireless CarPlay needs a head unit with Wi-Fi; without it, the USB cable works.

## 2. What an EntryNav2 looks like

The **home menu** is a row of tiles: *Media/Radio*, *Communication*, *My Vehicle* and more to the right. The selected tile has an orange-red header. A sketch of it:

<img src="images/entrynav2-home-menu.svg" alt="Sketch of the EntryNav2 home menu: three tiles, Media/Radio, Communication and My Vehicle" width="70%">

An EntryNav2 has this menu with or without navigation, on the 6.5-inch and the wider screens. A car whose home menu is a plain list of words instead of tiles has an older unit.

The two menus below are drawn after the screen of the reference car, a 2017 BMW F20 with the 6.5-inch screen. The last picture is a photo of it.

iDrive's **Media/Radio** menu. Lists are white text on black with one dark red bar on the selected line. After the install, *Apple CarPlay* is one of the entries:

<img src="images/idrive-media-menu.svg" alt="Drawing of the iDrive Media/Radio menu on an EntryNav2 with the Apple CarPlay entry selected" width="70%">

The CarPlay menu this project adds:

<img src="images/idrive-carplay-menu.svg" alt="Drawing of the Apple CarPlay menu in iDrive on an EntryNav2" width="70%">

CarPlay on the same screen:

<img src="images/carplay-live.jpg" alt="Apple CarPlay home screen on the 6.5-inch EntryNav2 screen of a BMW F20" width="70%">

The look alone does not settle it. Older units have similar menus, and the same 6.5-inch screen was fitted with the first EntryNav too. Use the checks below.

## 3. Checks without a laptop

**The map name, if the car has factory navigation.** iDrive shows the name of the installed map with its version, in the navigation or software information.

| Map name | Head unit | This project |
|---|---|---|
| *Road Map … **Way*** | **EntryNav2** | supported |
| *Road Map … **Route*** | EntryNav, first generation (from about 2014) | not supported |
| *Road Map … **Next***, ***Evo*** or ***Live*** | NBT, NBT Evo, MGU | not supported |

This rule comes from the [compatibility notes of EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto/blob/main/docs/COMPATIBILITY.md), which runs on the same head unit.

**A diagnostic app or a coder.** Any tool that lists the car's control units (ISTA, BimmerLink, E-Sys, a coder's laptop) shows the head unit by name. You are looking for `HU_ENTRYNAV2`. `HU_NBT`, `HU_NBT2`, `HU_MGU` and `HU_ENTRYNAV` are other units.

**What does not tell you:** the model year, the screen size, whether the car has navigation, and whether it has a touchscreen.

## 4. Units that are not supported

- **First-generation EntryNav** (about 2014 to 2017). It is a different head unit; this program relies on the EntryNav2's own software.
- **NBT, NBT Evo, MGU**, the larger head units. They run other systems.
- **Radios without iDrive software of this family**, such as the *Radio Professional* of a 2014 F20.
- A car that had an EntryNav2 **fitted afterwards** is fine: the unit counts, not the car.

## 5. The check with a laptop

If root SSH is open, the head unit answers for itself. Both commands only read.

```sh
ssh root@169.254.1.0 'cat /etc/version'
```

An EntryNav2 prints a date-like number such as `202402191339`. Then run the project's own check, as described in [First install](../README.md#first-install):

```sh
carplayd --compat
```

Lines starting with `@ok` are fine, `@info` is for your information, `@warn` means that something may be missing but CarPlay can still be installed, and a line starting with `@block` means: stop and ask, with the full output.

**`@warn|idrive_apps`: the CarPlay menu may not appear.** iDrive shows added apps only when BMW's own app system is switched on in the head unit's coding. A car sold without BMW Apps may have it off, as the F36 in the table below had. Its owner switched on `A4A`, `A4A_REMOTE_APPS` and `REMOTE_HMI` in the head unit's coding (single FDL settings in E-Sys, with the vehicle order left as it was) and the menu appeared ([#58](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/58)). This is one car's result: back up the head unit's coding first, and change nothing else. This was found by the [Android Auto project](https://github.com/Jiraiya43/EntryNav2-Android-Auto/blob/main/docs/INSTALLATION.md#troubleshooting). Without the menu, CarPlay starts by itself for the iPhone on the USB cable; iDrive then also reacts to the controller while CarPlay is on screen.

## 6. Cars reported so far

The first row is the car the project is developed on. The others are what their owners reported in issues and discussions, with the version they had then. Head units fitted to many more models: the [list of the Android Auto project](https://github.com/Jiraiya43/EntryNav2-Android-Auto/blob/main/docs/COMPATIBILITY.md#cars-tried) shows F20 to F36, G20, G30, G01 and others with the same unit.

| Car | Software (`/etc/version`) | Screen | What was seen |
|---|---|---|---|
| F20 LCI, 2017 (reference) | `202402191339` | 6.5-inch, 800×480 | USB, a wireless dongle, sound on the car's speakers, calls |
| F20 LCI, 2019 | `202207190806` | not recorded | works over USB with *Car speakers*; the owner tests the betas |
| F48 X1, 2019 | `201811150004` | not recorded | works over USB with sound on the car's speakers |
| F48 X1, 2019, unit without Wi-Fi | `202402191339` | not recorded | works over USB; a wireless dongle works with sound over the car's Bluetooth ([#72](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/72)) |
| F39 X2, 2019, unit without Wi-Fi | not given | 10.25-inch, 1440×540 | works over USB ([discussion #74](https://github.com/oguzkarcan/EntryNav2-CarPlay/discussions/74)) |
| F44 2 Series Gran Coupé, 2020 | `202012141616` | not recorded | works; arrows, compass and the experimental map on its Ethernet cluster ([#73](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/73)) |
| F36 4 Series, 2017 | `201701181802` | not recorded | CarPlay runs; the CarPlay menu appeared after iDrive's app system was switched on by coding ([#58](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/58)) |

Not tried by anyone yet: a car with **factory CarPlay** already working.

## 7. Still not sure?

Open a [discussion](https://github.com/oguzkarcan/EntryNav2-CarPlay/discussions) and include:

- the model, the year and the screen size,
- a photo of iDrive's main menu and of the software or map version page,
- the output of `cat /etc/version` and `carplayd --compat` if SSH is open.

Please leave out the VIN, phone names and anything else that identifies you.
