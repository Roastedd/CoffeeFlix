#-------------------------------------------------------------------------------
.SUFFIXES:
#-------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)

#-------------------------------------------------------------------------------
# APP_NAME sets the long name of the application
# APP_SHORTNAME sets the short name of the application
# APP_AUTHOR sets the author of the application
#-------------------------------------------------------------------------------
APP_NAME       := CoffeeFlix
APP_SHORTNAME  := CoffeeFlix
APP_AUTHOR     := Roastedd

# Release build by default; `make DEBUG=1` for an unoptimized build with logs
DEBUG          ?= 0

include $(DEVKITPRO)/wut/share/wut_rules

#-------------------------------------------------------------------------------
# TARGET is the name of the output
# BUILD is the directory where object files & intermediate files will be placed
# SOURCES is a list of directories containing source code
# DATA is a list of directories containing data files
# INCLUDES is a list of directories containing header files
# CONTENT is the path to the bundled folder that will be mounted as /vol/content/
# ICON is the game icon, leave blank to use default rule
# TV_SPLASH is the image displayed during bootup on the TV, leave blank to use default rule
# DRC_SPLASH is the image displayed during bootup on the DRC, leave blank to use default rule
# BOOT_SOUND is the sound that plays during bootup on DRC and TV, leave blank to use default rule
#-------------------------------------------------------------------------------

TARGET      := coffeeflix
BUILD       := build

# Find all subdirectories recursively inside src/
SOURCES     := $(shell find src -type d -not -path 'src/platform/desktop*' -not -path 'src/platform/android*')
DATA        :=

# Objects are named by basename, so two sources with the same file name in
# different folders would silently overwrite each other: refuse to build.
ifneq ($(BUILD),$(notdir $(CURDIR)))
DUPLICATES  := $(shell find src -name '*.cpp' -o -name '*.c' | grep -v 'src/platform/desktop' | grep -v 'src/platform/android' | xargs -rn1 basename | sort | uniq -d)
ifneq ($(strip $(DUPLICATES)),)
$(error Duplicate source file names (rename one of each): $(DUPLICATES))
endif
endif

# Include all source subdirectories for headers as well
INCLUDES    := $(SOURCES)

CONTENT     := content/
ICON        := branding/icon.png
TV_SPLASH   := branding/splash_tv.png
DRC_SPLASH  := branding/splash_drc.png
BOOT_SOUND  := branding/bootSound.btsnd

#-------------------------------------------------------------------------------
# options for code generation
#-------------------------------------------------------------------------------
ARCH 		:= -mcpu=750 -meabi -mhard-float

ifeq ($(DEBUG),1)
OPTFLAGS 	:= -O0 -g -DDEBUG
else
OPTFLAGS 	:= -O2 -g -ffunction-sections -fdata-sections -fomit-frame-pointer
endif

CFLAGS 		:= -Wall -Werror -Wno-unused-function -Wno-sign-compare $(OPTFLAGS) $(ARCH) \
			   -I$(DEVKITPRO)/portlibs/ppc/include/freetype2 \
			   $(INCLUDE) -D__WIIU__ -D__WUT__

# make NO_USB=1: no USB drives and no USB DVD drive. The public repository keeps a file named no-usb-in-this-build in its top
# folder (the export never touches it), so its builds leave USB out without anyone having to remember the option.
ifneq ($(wildcard no-usb-in-this-build),)
NO_USB := 1
endif
ifeq ($(NO_USB),1)
CFLAGS 		+= -DCOFFEEFLIX_NO_USB
endif

CXXFLAGS 	:= $(CFLAGS) -std=gnu++20

ASFLAGS 	:= -g $(ARCH)
# The app's own condition variables instead of wut's (src/platform/wiiu/cond_wait_wiiu.cpp). OLD_COND_WAITS=1: a build without them, to compare.
ifneq ($(OLD_COND_WAITS),1)
COND_WAITS 	:= $(foreach f,wait wait_recursive signal broadcast close,-Wl,--wrap=__syscall_cond_$(f))
endif
LDFLAGS 	:= -g $(ARCH) $(RPXSPECS) -Wl,--gc-sections -Wl,--wrap=__malloc_lock -Wl,--wrap=__malloc_unlock $(COND_WAITS) -Wl,-Map,$(notdir $*.map)

PKGCONF 	:= $(DEVKITPRO)/portlibs/wiiu/bin/powerpc-eabi-pkg-config
LIBS 		:= -lavformat -lavcodec -lswresample -lswscale -lavutil -lsmb2 -lmocha \
			   $(shell $(PKGCONF) --libs --static SDL2_ttf SDL2_image libcurl jansson libzip) \
			   -ltinyxml2 -lgif -ljpeg -lbrotlidec -lbrotlicommon -lmbedtls -lmbedx509 -lmbedcrypto -lz -lwut -lm

#-------------------------------------------------------------------------------
# list of directories containing libraries, this must be the top level
# containing include and lib
#-------------------------------------------------------------------------------
LIBDIRS 	:= $(TOPDIR)/deps/install $(PORTLIBS) $(WUT_ROOT)

# Follow the same -L precedence as the link command. Copied SDK overlays can be
# older than the patches in this checkout, and changing an archive must relink.
FFMPEG_ARCHIVE := $(firstword $(foreach dir,$(LIBDIRS),$(wildcard $(dir)/lib/libavformat.a)))
NATIVE_ARCHIVES := $(foreach lib,$(patsubst -l%,%,$(filter -l%,$(LIBS))),$(firstword $(foreach dir,$(LIBDIRS),$(wildcard $(dir)/lib/lib$(lib).a))))

#-------------------------------------------------------------------------------
# no real need to edit anything past this point unless you need to add additional
# rules for different file extensions
#-------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#-------------------------------------------------------------------------------

# The version the app reports (src/core/version.hpp): CI passes the release tag, other builds
# ask git. The header is rewritten only when it changes, so only what includes it rebuilds.
APP_VERSION ?= $(shell git describe --tags --always 2>/dev/null | sed 's/^v//')
$(shell mkdir -p $(BUILD) && printf '#define APP_VERSION "%s"\n' '$(or $(APP_VERSION),dev)' > $(BUILD)/app_version.h.new \
	&& (cmp -s $(BUILD)/app_version.h.new $(BUILD)/app_version.h || cp $(BUILD)/app_version.h.new $(BUILD)/app_version.h); \
	rm -f $(BUILD)/app_version.h.new)

export OUTPUT := $(CURDIR)/$(TARGET)
export TOPDIR := $(CURDIR)

export VPATH := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                $(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES   := $(notdir $(foreach dir,$(SOURCES),$(wildcard $(dir)/*.c)))
CPPFILES := $(notdir $(foreach dir,$(SOURCES),$(wildcard $(dir)/*.cpp)))
SFILES   := $(notdir $(foreach dir,$(SOURCES),$(wildcard $(dir)/*.s)))
BINFILES := $(notdir $(foreach dir,$(DATA),$(wildcard $(dir)/*.*)))

#-------------------------------------------------------------------------------
# use CXX for linking C++ projects, CC for standard C
#-------------------------------------------------------------------------------
ifeq ($(strip $(CPPFILES)),)
#-------------------------------------------------------------------------------
    export LD := $(CC)
#-------------------------------------------------------------------------------
else
#-------------------------------------------------------------------------------
    export LD := $(CXX)
#-------------------------------------------------------------------------------
endif
#-------------------------------------------------------------------------------

export OFILES_BIN := $(addsuffix .o,$(BINFILES))
export OFILES_SRC := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES     := $(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN := $(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                  -I$(CURDIR)/$(BUILD)

export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifneq (,$(strip $(CONTENT)))
    export APP_CONTENT := $(TOPDIR)/$(CONTENT)
endif

ifneq (,$(strip $(ICON)))
    export APP_ICON := $(TOPDIR)/$(ICON)
else ifneq (,$(wildcard $(TOPDIR)/$(TARGET).png))
    export APP_ICON := $(TOPDIR)/$(TARGET).png
else ifneq (,$(wildcard $(TOPDIR)/icon.png))
    export APP_ICON := $(TOPDIR)/icon.png
endif

ifneq (,$(strip $(TV_SPLASH)))
    export APP_TV_SPLASH := $(TOPDIR)/$(TV_SPLASH)
else ifneq (,$(wildcard $(TOPDIR)/tv-splash.png))
    export APP_TV_SPLASH := $(TOPDIR)/tv-splash.png
else ifneq (,$(wildcard $(TOPDIR)/splash.png))
    export APP_TV_SPLASH := $(TOPDIR)/splash.png
endif

ifneq (,$(strip $(DRC_SPLASH)))
    export APP_DRC_SPLASH := $(TOPDIR)/$(DRC_SPLASH)
else ifneq (,$(wildcard $(TOPDIR)/drc-splash.png))
    export APP_DRC_SPLASH := $(TOPDIR)/drc-splash.png
else ifneq (,$(wildcard $(TOPDIR)/splash.png))
    export APP_DRC_SPLASH := $(TOPDIR)/splash.png
endif

ifneq (,$(strip $(BOOT_SOUND)))
    export APP_BOOT_SOUND := $(TOPDIR)/$(BOOT_SOUND)
else ifneq (,$(wildcard $(TOPDIR)/bootSound.btsnd))
    export APP_BOOT_SOUND := $(TOPDIR)/bootSound.btsnd
endif

.PHONY: $(BUILD) clean all

#-------------------------------------------------------------------------------
all: $(BUILD)

$(BUILD): check-native-ffmpeg
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

#-------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).wuhb $(TARGET).rpx $(TARGET).elf

#-------------------------------------------------------------------------------
else
.PHONY: all

DEPENDS := $(OFILES:.o=.d)

#-------------------------------------------------------------------------------
# main targets
#-------------------------------------------------------------------------------
all : $(OUTPUT).wuhb

# The public Twitch Client ID is bundled content, not a C++ input. Updating it
# must repack the WUHB even when the executable itself has not changed.
$(OUTPUT).wuhb : $(OUTPUT).rpx $(TOPDIR)/content/twitch-client-id.txt
$(OUTPUT).rpx  : $(OUTPUT).elf
$(OUTPUT).elf  : $(OFILES) $(NATIVE_ARCHIVES) | check-native-ffmpeg

$(OFILES_SRC) : $(HFILES_BIN)

#-------------------------------------------------------------------------------
# you need a rule like this for each extension you use as binary data
#-------------------------------------------------------------------------------
%.bin.o %_bin.h : %.bin
#-------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

#-------------------------------------------------------------------------------
endif
#-------------------------------------------------------------------------------

.PHONY: check-native-ffmpeg
check-native-ffmpeg:
	@bash $(TOPDIR)/tools/check-native-ffmpeg.sh "$(FFMPEG_ARCHIVE)" "$(NM)" "$(AR)"
