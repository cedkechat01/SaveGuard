.DEFAULT_GOAL := all
include $(DEVKITPRO)/wups/share/wups_rules

LD := $(CXX)
OFILES := main.o
DEPSDIR := .
LIBDIRS := $(WUPS_ROOT) $(WUT_ROOT) $(WUT_ROOT)/usr
CPPFLAGS := $(foreach dir,$(LIBDIRS),-I$(dir)/include)
CPPFLAGS += -D__WIIU__ -D__WUT__ -D__WUPS__
CXXFLAGS := $(MACHDEP) -O2 -Wall -Wextra -std=gnu++20
LDFLAGS := $(MACHDEP) $(RPXSPECS) $(WUPSSPECS)
LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
LIBS := -lwups -lmocha -lwut

.PHONY: all
all: SaveGuard.wps

SaveGuard.wps: SaveGuard.elf
SaveGuard.elf: $(OFILES)

-include main.d
