# Makefile for openmediavault-fanctl
#
# Builds the small C helper and installs everything into DESTDIR.
# `make deb` produces a Debian package through dpkg-buildpackage.

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
PREFIX  ?= /usr
DESTDIR ?=
OMV_SHARE = $(DESTDIR)$(PREFIX)/share/openmediavault
WB        = $(OMV_SHARE)/workbench

.PHONY: all install clean deb

all: src/fanreg

src/fanreg: src/fanreg.c
	$(CC) $(CFLAGS) -o $@ $<

install: all
	install -d $(DESTDIR)$(PREFIX)/sbin
	install -m 0755 src/fanreg     $(DESTDIR)$(PREFIX)/sbin/fanreg
	install -m 0755 src/fanctld.py $(DESTDIR)$(PREFIX)/sbin/fanctld
	install -m 0755 src/fanbeep.py $(DESTDIR)$(PREFIX)/sbin/fanbeep

	install -d $(DESTDIR)/etc
	install -m 0644 etc/fanctl.conf $(DESTDIR)/etc/fanctl.conf

	install -d $(DESTDIR)/lib/systemd/system
	install -m 0644 etc/fanctl.service $(DESTDIR)/lib/systemd/system/fanctl.service

	install -d $(DESTDIR)/var/www/openmediavault
	install -m 0644 web/fanctl-curve.html $(DESTDIR)/var/www/openmediavault/fanctl-curve.html

	install -d $(DESTDIR)/var/www/openmediavault/rpc
	install -m 0644 web/rpc/fanctl-web.inc \
		$(DESTDIR)/var/www/openmediavault/rpc/fanctl-web.inc

	install -d $(OMV_SHARE)/engined/rpc
	install -m 0644 omv/usr/share/openmediavault/engined/rpc/fanctl.inc \
		$(OMV_SHARE)/engined/rpc/fanctl.inc

	install -d $(OMV_SHARE)/locale/ru_RU
	install -m 0644 omv/usr/share/openmediavault/locale/ru_RU/openmediavault-fanctl.po \
		$(OMV_SHARE)/locale/ru_RU/openmediavault-fanctl.po

	install -d $(WB)/component.d $(WB)/dashboard.d $(WB)/navigation.d $(WB)/route.d
	install -m 0644 omv/usr/share/openmediavault/workbench/component.d/omv-services-fanctl-settings-form-page.yaml \
		$(WB)/component.d/
	install -m 0644 omv/usr/share/openmediavault/workbench/dashboard.d/fanctl.yaml \
		$(WB)/dashboard.d/
	install -m 0644 omv/usr/share/openmediavault/workbench/dashboard.d/fanctl_rpm.yaml \
		$(WB)/dashboard.d/
	install -m 0644 omv/usr/share/openmediavault/workbench/dashboard.d/fanctl_smart.yaml \
		$(WB)/dashboard.d/
	install -m 0644 omv/usr/share/openmediavault/workbench/navigation.d/services.fanctl.yaml \
		$(WB)/navigation.d/
	install -m 0644 omv/usr/share/openmediavault/workbench/route.d/services.fanctl.yaml \
		$(WB)/route.d/

clean:
	rm -f src/fanreg

deb:
	dpkg-buildpackage -us -uc -b
