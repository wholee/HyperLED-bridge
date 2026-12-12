# Makefile for hyperled-bridge
#
# Compile-time feature flags (all default to 1 in full builds):
#   HYPERLED_ENABLE_PIPEWIRE  - Gamescope & PipeWire stream capture (requires libpipewire-0.3)
#   HYPERLED_ENABLE_PORTAL    - Wayland xdg-desktop-portal ScreenCast (requires libsystemd + PipeWire)
#   HYPERLED_ENABLE_X11       - X11 root-window MIT-SHM / XGetImage capture (requires x11 xext)
#   HYPERLED_ENABLE_KMS       - DRM/KMS zero-copy scanout capture (requires libdrm)
#
# Targets:
#   make          -> builds 'hyperled-bridge' with all enabled backends
#   make kms      -> builds 'hyperled-bridge-kms' linking ONLY libdrm, egl, glesv2 (no PipeWire/systemd/X11)
#   make tray     -> builds 'hyperled-tray' (sd-bus StatusNotifierItem + dbusmenu tray daemon)
#   make clean    -> removes built binaries

CC         ?= gcc
PKG_CONFIG ?= pkg-config
CFLAGS     ?= -O2 -Wall -Wextra
LDFLAGS    ?=

HYPERLED_ENABLE_PIPEWIRE ?= 1
HYPERLED_ENABLE_PORTAL   ?= $(HYPERLED_ENABLE_PIPEWIRE)
HYPERLED_ENABLE_X11      ?= 1
HYPERLED_ENABLE_KMS      ?= 1

SRCS := $(wildcard src/*.c)
OUT  ?= hyperled-bridge

PKGS := egl glesv2
ifeq ($(HYPERLED_ENABLE_PIPEWIRE),1)
PKGS += libpipewire-0.3
endif
ifeq ($(HYPERLED_ENABLE_PORTAL),1)
PKGS += libsystemd
endif
ifeq ($(HYPERLED_ENABLE_X11),1)
PKGS += x11 xext
endif
ifeq ($(HYPERLED_ENABLE_KMS),1)
PKGS += libdrm
endif

FEATURE_DEFS := \
	-DHYPERLED_ENABLE_PIPEWIRE=$(HYPERLED_ENABLE_PIPEWIRE) \
	-DHYPERLED_ENABLE_PORTAL=$(HYPERLED_ENABLE_PORTAL) \
	-DHYPERLED_ENABLE_X11=$(HYPERLED_ENABLE_X11) \
	-DHYPERLED_ENABLE_KMS=$(HYPERLED_ENABLE_KMS)

PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS))
PKG_LIBS   := $(shell $(PKG_CONFIG) --libs $(PKGS))

TRAY_OUT     ?= hyperled-tray
TRAY_CFLAGS  := $(shell $(PKG_CONFIG) --cflags libsystemd)
TRAY_LIBS    := $(shell $(PKG_CONFIG) --libs libsystemd)

.PHONY: all kms tray clean

all: $(OUT)

$(OUT): $(SRCS) src/bridge.h
	$(CC) $(CFLAGS) -Isrc $(FEATURE_DEFS) $(PKG_CFLAGS) $(SRCS) -o $@ $(LDFLAGS) $(PKG_LIBS)

kms:
	$(MAKE) OUT=hyperled-bridge-kms \
		HYPERLED_ENABLE_PIPEWIRE=0 \
		HYPERLED_ENABLE_PORTAL=0 \
		HYPERLED_ENABLE_X11=0 \
		HYPERLED_ENABLE_KMS=1

tray: $(TRAY_OUT)

$(TRAY_OUT): tray/tray.c
	$(CC) $(CFLAGS) $(TRAY_CFLAGS) tray/tray.c -o $@ $(LDFLAGS) $(TRAY_LIBS)

clean:
	rm -f hyperled-bridge hyperled-bridge-kms hyperled-tray
