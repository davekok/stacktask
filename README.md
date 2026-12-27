# stacktask

A vertical task bar for labwc, a sibling of
[stackterm](https://github.com/davekok/stackterm) and
[stackfolder](https://github.com/davekok/stackfolder).

The bar sits on the left edge of the first monitor, as wide as their tab
strips and in the same labwc theme colour (`#353535`). From the top:

- **Pinned apps**, in the order of `~/.config/stacktask/pinned`. A pinned app
  that is not running is drawn dimmed.
- **Other running apps**, in the order they were opened.
- **+** opens the launcher.

At the bottom: the **tray** icons, the **clock** and **⋮**.

Each app has one icon, with a number when it has more than one window. The
app with the focused window is highlighted.

| On an app icon | Action                                                         |
|----------------|----------------------------------------------------------------|
| Click          | Start it; raise its window; with several windows, cycle them   |
| Middle-click   | New window                                                     |
| Right-click    | Its windows, New window, Pin / Unpin, Close (all windows)      |

Clicking the app whose window already has focus does nothing.

## Pinned apps

`~/.config/stacktask/pinned` lists one desktop file ID per line, without
`.desktop`, top to bottom. Every line ends with a newline, the last one
included; there are no comments or empty lines. Each line needs a desktop
file in the usual application folders (`~/.local/share/applications` comes
first): lines without one are skipped with a warning on stderr. The file is
created on first start:

    firefox
    jetbrains-phpstorm
    nl.davekok.StackFolder
    nl.davekok.StackTerm

Changes to the file show at once. Pin / Unpin in the menus rewrites it.

## Launcher

A search field over a grid of the menu categories (Internet, Development,
Office, ...). Click a category to open it: a side panel lists the categories
with the chosen one highlighted, next to a grid of its subcategories and apps.
A category of 20 apps or fewer shows them all at once; a larger one groups
them in subcategories (Text editors, IDEs, ...) that at least two apps
share, and clicking one adds a second side panel. Typing searches name, generic name,
keywords and command; Enter starts the first match.

Escape (or the mouse's back button) clears the search or goes back a level,
and closes the launcher at the top. A click beside it closes it too.
Right-click an app for Pin to bar / Unpin from bar.

Running `stacktask` again toggles the launcher, so a key binding in labwc's
`rc.xml` can open it:

    <keybind key="W-space"><action name="Execute" command="stacktask"/></keybind>

## Tray, clock and session menu

Tray icons use StatusNotifierItem: nm-applet, blueman, pasystray and the like.
Click activates (or opens the menu), right-click opens the menu, scroll is
passed on (pasystray changes the volume). While another panel provides the
tray service stacktask uses it, and takes over when that panel quits.

The clock shows 24-hour time; click it for a calendar, a floating card in
the same place as the ⋮ card (Escape or a click beside it closes it).

stacktask is also the notification daemon (org.freedesktop.Notifications):
pop-ups appear together in one card in the bottom left, right of the bar,
newest on top, the card growing with each one, up to five. Each goes after
6 seconds (or the time the app asks for); critical ones stay, with a red
title and the card edged in red, until clicked. A click runs the app's default action
if it has one and dismisses the pop-up; other actions show as buttons.

⋮ opens a floating card in the same place, over the pop-ups: the
notifications of the last minute, newest first with their age, then Do not
disturb, Lock screen, Log out, Restart and Shut down, and last the name and
version. Escape or a click beside the card closes it.

With Do not disturb checked, notifications do not pop up (critical ones
still do); an orange dot on ⋮ says some came in. The card then lists them
all, however old, until it closes. Do not disturb is off again when
stacktask starts.

Inside an Xfce session the session actions go through xfce4-session.
Elsewhere, or when Xfce has no lock command set, locking runs gtklock (or
swaylock), logging out runs `labwc --exit` and restart / shut down go to
logind.

The launcher and the card are also app actions, for key bindings:

    gdbus call --session --dest nl.davekok.StackTask \
        --object-path /nl/davekok/StackTask \
        --method org.gtk.Actions.Activate session [] {}

(`launcher` for the launcher, `calendar` for the calendar,
`do-not-disturb` to switch Do not disturb on or off.)

## Build

    su -c 'apt install build-essential pkg-config libgtk-4-dev libgtk4-layer-shell-dev libwayland-dev gtklock'
    make
    ./stacktask
    make install        # to ~/.local: binary, .desktop file and icon
                        # (PREFIX=/usr/local to change)

To start it with the session, add it to labwc's autostart, e.g.
`~/.config/xfce4/labwc/autostart` for the Xfce session:

    stacktask &

## Stack session

`session/` holds a login session that runs labwc with stacktask as the bar,
without Xfce: its labwc config (`rc.xml`, `environment`, `autostart`, made
from the Xfce session's) goes in `~/.config/stack/labwc/`, and as root

    su -c /home/davekok/src/stacktask/session/install.sh

installs `stack-session` and the session file, so "Stack" shows on the login
screen. The autostart starts stacktask (which also shows notifications),
swayidle (locks after 15 minutes), swaybg (wallpaper), the polkit agent,
nm-applet, blueman, pasystray and moolticute.
`session/dbus/org.freedesktop.Notifications.service`, installed to
`~/.local/share/dbus-1/services/`, makes D-Bus start stacktask rather than
another notification daemon should an app notify while none runs. Super+Space opens the
launcher.

Screenshots go through `stack-screenshot` (grim and slurp): Print takes the
whole screen, Shift+Print an area you drag out, Alt+Print a monitor you
click. They are saved in `~/Pictures/Screenshots`, copied to the clipboard
when `wl-copy` (wl-clipboard) is installed, and announced as a notification.
Ctrl+Shift+Escape opens btop in stackterm.

## License

StackTask is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. See [LICENSE](LICENSE).
