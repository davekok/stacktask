# stacktask

A vertical task bar for labwc, a sibling of
[stackterm](https://github.com/davekok/stackterm) and
[stackfolder](https://github.com/davekok/stackfolder).

![StackTask on the left edge with Firefox, StackFolder and StackTerm pinned, and the launcher open on its app categories over the Debian wallpaper](docs/screenshot.png)

The bar sits on the left edge of the first monitor, as wide as their tab
strips and in the colours of the Stack theme (see [Theme](#theme)). From
the top:

- **Pinned apps**, in the order of `~/.stack/stacktask/pinned`. A pinned app
  that is not running is drawn dimmed.
- **Other running apps**, in the order they were opened or put in.
- **+** opens the launcher.

At the bottom: the **parked** apps, the **tray** icons, the **clock** and **⋮**.

Each app has one icon, with a number when it has more than one window. The
app with the focused window is highlighted.

| On an app icon | Action                                                         |
|----------------|----------------------------------------------------------------|
| Click          | Start it; raise its window; with several windows, cycle them   |
| Middle-click   | Park a running app at the bottom, or bring a parked one back   |
| Shift+middle-click | Close all its windows                                      |
| Drag           | Move it (see below)                                            |
| Right-click    | Its windows, New window, Park / Unpark, Pin / Unpin, Close (all windows), Move to top / up / down / to bottom |

Clicking the app whose window already has focus does nothing.
In the menu, each window's row raises that window; the ✕ at the row's end
closes it.

Drag an icon to move it: a line shows where it goes. Among the pinned apps
it pins the app (one with a desktop file), among the running apps it unpins
it, below the + it parks it. Right between the pinned and the running apps
an icon stays in its own group. A parked app stays parked until its last
window closes; pinned apps aren't parked. Unpinning an app that isn't
running takes it off the bar.

## Pinned apps

`~/.stack/stacktask/pinned` lists one desktop file ID per line, without
`.desktop`, top to bottom. Every line ends with a newline, the last one
included; there are no comments or empty lines. Each line needs a desktop
file in the usual application folders (`~/.local/share/applications` comes
first): lines without one are skipped with a warning on stderr. The file is
created on first start:

    firefox
    jetbrains-phpstorm
    nl.davekok.StackFolder
    nl.davekok.StackTerm

Changes to the file show at once. Pin / Unpin in the menus, and moving or
dragging a pinned app, rewrite it.

Earlier versions kept the file in `~/.config/stacktask/pinned`. On start,
stacktask moves it to `~/.stack/stacktask/pinned` if the new one doesn't
exist yet (creating `~/.stack`, mode 0700, if needed). If both exist the new
one is used and the old one is left alone; the old path isn't read anymore.

## Launcher

A search field over a grid of the menu categories (Internet, Development,
Office, ...). Click a category to open it: a side panel lists the categories
with the chosen one highlighted, next to a grid of its subcategories and apps.
A category of 20 apps or fewer shows them all at once; a larger one groups
them in subcategories (Text editors, IDEs, ...) that at least two apps
share, and clicking one adds a second side panel. Typing searches name, generic name,
keywords and command; Enter starts the first match. The search field keeps
the keyboard at every level. In a category the search stays in it (the
field says which, "Search Accessories"), with the side panels still there.

The list icon right of the search field shows all apps instead, in two
columns read top down, icons on the outer edges. Typing filters it.

The launcher is as tall in every view: room for ten rows of that list.
What doesn't fit scrolls.

At the bottom right are the session icons, as on the ⋮ card: a blue info
icon that only shows the name and version, Lock screen, Log out, Restart
and Shut down (red). Hovering an icon names it beside the icons, in place
of a tooltip.

Escape (or the mouse's back button) clears the search, leaves the all-apps
list or goes back a level, and closes the launcher at the top. A click beside it closes it too.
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
notifications of the last minute, newest first with their age ("No recent
notifications" when there are none), right under them Do not disturb, then
Theme… (when the Stack theme library is installed) and the session icons of
the launcher. Escape or a click beside the card closes it.

With Do not disturb checked, notifications do not pop up (critical ones
still do); an orange dot on ⋮ says some came in. The card then lists them
all, however old, until it closes. Do not disturb is off again when
stacktask starts.

Locking runs [StackLock](https://github.com/davekok/stacklock) (or gtklock,
or swaylock), logging out runs `labwc --exit`, and restart and shut down go
to logind.

The launcher and the card are also app actions, for key bindings:

    gdbus call --session --dest nl.davekok.StackTask \
        --object-path /nl/davekok/StackTask \
        --method org.gtk.Actions.Activate session [] {}

(`launcher` for the launcher, `calendar` for the calendar,
`do-not-disturb` to switch Do not disturb on or off.)

## Theme

The colours and fonts come from the Stack theme library
([stack-theme](https://github.com/davekok/stack-theme)), when it's
installed: stacktask loads `libstacktheme.so.0` at run time and follows the
theme as it changes, without a restart. Theme… in the ⋮ card opens the
library's theme dialog, where the theme for the whole desktop is picked and
edited. Without the library stacktask uses the built-in Stack Dark colours,
looks as it always did, and the card has no Theme… row. There's no build
dependency on stack-theme: [stack-ui](https://github.com/davekok/stack-ui),
the library the Stack apps share, loads it.

## Build

    su -c 'apt install build-essential pkg-config stack-ui-dev libgtk-4-dev libgtk4-layer-shell-dev libwayland-dev'
    make
    ./stacktask
    make install        # to ~/.local: binary, .desktop file, icon and the
                        # D-Bus service file (PREFIX=/usr/local to change)

The D-Bus service file makes D-Bus start stacktask should an app notify
while nothing shows notifications.

The Stack session below starts it. To start it with another labwc session,
add it to that session's autostart:

    stacktask &

## Stack session

The Stack session, which runs labwc with stacktask as the bar, lives in
[stack-desktop](https://github.com/davekok/stack-desktop).

## License

StackTask is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. See [LICENSE](LICENSE).
