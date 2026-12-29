# gtk4-layer-shell must come before libwayland-client on the link line
PKGS    = gtk4-layer-shell-0 gtk4 gtk4-wayland gio-unix-2.0 wayland-client
PREFIX ?= $(HOME)/.local
APP_ID  = nl.davekok.StackTask
VERSION = 0.2.7
# fixed sizes that also get the icon: some programs (mako) only look there
ICON_SIZES = 16 24 32 48

PROTO   = wlr-foreign-toplevel-management-unstable-v1
GEN     = $(PROTO)-client-protocol.h $(PROTO)-protocol.c

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -DVERSION=\"$(VERSION)\" -I. $(shell pkg-config --cflags $(PKGS))
# the Stack theme client dlopen()s libstacktheme: dlopen is in libc since
# glibc 2.34, older systems need LDLIBS=-ldl
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm

stacktask: main.c $(GEN) client/stack-theme-client.h client/stack-theme-defaults.h Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ main.c $(PROTO)-protocol.c $(LDFLAGS) $(LDLIBS)

$(PROTO)-client-protocol.h: protocols/$(PROTO).xml
	wayland-scanner client-header $< $@

$(PROTO)-protocol.c: protocols/$(PROTO).xml
	wayland-scanner private-code $< $@

install: stacktask
	install -Dm755 stacktask $(DESTDIR)$(PREFIX)/bin/stacktask
	sed -e 's|@BINDIR@|$(PREFIX)/bin|' -e 's|@APP_ID@|$(APP_ID)|' stacktask.desktop.in > $(APP_ID).desktop
	install -Dm644 $(APP_ID).desktop $(DESTDIR)$(PREFIX)/share/applications/$(APP_ID).desktop
	install -Dm644 $(APP_ID).svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	for size in $(ICON_SIZES); do \
	    install -Dm644 $(APP_ID).svg \
	        $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${size}x$${size}/apps/$(APP_ID).svg; \
	done
	sed -e 's|@BINDIR@|$(PREFIX)/bin|' notifications.service.in > notifications.service
	install -Dm644 notifications.service \
	    $(DESTDIR)$(PREFIX)/share/dbus-1/services/$(APP_ID).Notifications.service
	# caches are for installs on this machine (a stale icon cache hides new
	# icons from GTK); a package's triggers do its own
	if [ -z "$(DESTDIR)" ]; then \
	    update-desktop-database -q $(PREFIX)/share/applications 2>/dev/null || true; \
	    gtk-update-icon-cache -q -f -t $(PREFIX)/share/icons/hicolor 2>/dev/null || true; \
	fi

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/share/dbus-1/services/$(APP_ID).Notifications.service
	rm -f $(DESTDIR)$(PREFIX)/bin/stacktask \
	      $(DESTDIR)$(PREFIX)/share/applications/$(APP_ID).desktop \
	      $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	for size in $(ICON_SIZES); do \
	    rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${size}x$${size}/apps/$(APP_ID).svg; \
	done

clean:
	rm -f stacktask $(APP_ID).desktop notifications.service $(GEN)

.PHONY: install uninstall clean
