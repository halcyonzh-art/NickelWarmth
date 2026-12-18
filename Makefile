include NickelHook/NickelHook.mk

override LIBRARY  := src/libnickelwarmth.so
override SOURCES  += src/nickelwarmth.cc
override PKGCONF  += Qt5Widgets
override VERSION  := v0-observe
override CFLAGS   += -Wall -Wextra -fvisibility=hidden
override CXXFLAGS += -std=gnu++11 -Wall -Wextra -Wno-missing-field-initializers -fvisibility=hidden -fvisibility-inlines-hidden
override KOBOROOT += res/uninstall:/mnt/onboard/.adds/nickelwarmth/uninstall

override SKIPCONFIGURE += strip
strip:
	$(STRIP) --strip-unneeded src/libnickelwarmth.so
.PHONY: strip

include NickelHook/NickelHook.mk
