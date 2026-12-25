STATIC_LINKING=0
HAVE_VULKAN ?= 0

ifeq ($(platform),)
platform = unix
ifeq ($(shell uname -a),)
   platform = win
else ifneq ($(findstring MINGW,$(shell uname -a)),)
   platform = win
else ifneq ($(findstring Darwin,$(shell uname -a)),)
   platform = osx
else ifneq ($(findstring win,$(shell uname -a)),)
   platform = win
endif
endif

TARGET_NAME := 3dengine
GIT_VERSION := " $(shell git rev-parse --short HEAD || echo unknown)"
ifneq ($(GIT_VERSION)," unknown")
	CFLAGS += -DGIT_VERSION=\"$(GIT_VERSION)\"
endif

ifneq (,$(findstring unix,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.so
   fpic := -fPIC
   SHARED := -shared -Wl,--version-script=link.T -Wl,--no-undefined
   HAVE_VULKAN := 1
ifneq (,$(findstring gles,$(platform)))
   GLES = 1
else
   GL_LIB := -lGL
endif

else ifneq (,$(findstring osx,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.dylib
   fpic := -fPIC
   SHARED := -dynamiclib
   GL_LIB := -framework OpenGL
   HAVE_METAL ?= 1
   DEFINES += -DOSX
   CFLAGS += $(DEFINES)
   OSXVER = `sw_vers -productVersion | cut -d. -f 2`
   OSX_LT_MAVERICKS = `(( $(OSXVER) <= 9)) && echo "YES"`
   # 10.1 predates arm64 by two decades; it was being passed on every
   # macOS build even though OSX_LT_MAVERICKS was computed and never read.
   ifeq ($(OSX_LT_MAVERICKS),"YES")
      MINVERSION = -mmacosx-version-min=10.1
   endif
   fpic += -fPIC $(MINVERSION)

   # The buildbot's arm64 job cross-compiles and hands the target triple
   # and SDK down in these; without them the build follows the host and
   # the job's own lipo check rejects the result.
   ifeq ($(CROSS_COMPILE),1)
      TARGET_RULE = -target $(LIBRETRO_APPLE_PLATFORM) -isysroot $(LIBRETRO_APPLE_ISYSROOT)
      CFLAGS   += $(TARGET_RULE)
      LDFLAGS  += $(TARGET_RULE)
   endif

else ifneq (,$(findstring armv,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.so
   CC = gcc
   fpic := -fPIC
   SHARED := -shared -Wl,--version-script=link.T -Wl,--no-undefined
   CFLAGS += -I.
   LIBS :=
ifneq (,$(findstring gles,$(platform)))
   GLES := 1
else
   GL_LIB := -lGL
endif
ifneq (,$(findstring cortexa8,$(platform)))
   CFLAGS += -marm -mcpu=cortex-a8
else ifneq (,$(findstring cortexa9,$(platform)))
   CFLAGS += -marm -mcpu=cortex-a9
endif
   CFLAGS += -marm
ifneq (,$(findstring neon,$(platform)))
   CFLAGS += -mfpu=neon
   HAVE_NEON = 1
endif
ifneq (,$(findstring softfloat,$(platform)))
   CFLAGS += -mfloat-abi=softfp
else ifneq (,$(findstring hardfloat,$(platform)))
   CFLAGS += -mfloat-abi=hard
endif
   CFLAGS += -DARM
else ifeq ($(platform), theos_ios)
DEPLOYMENT_IOSVERSION = 5.0
TARGET = iphone:latest:$(DEPLOYMENT_IOSVERSION)
ARCHS = armv7 armv7s
TARGET_IPHONEOS_DEPLOYMENT_VERSION=$(DEPLOYMENT_IOSVERSION)
THEOS_BUILD_DIR := objs
include $(THEOS)/makefiles/common.mk

LIBRARY_NAME = $(TARGET_NAME)_libretro_ios
DEFINES += -DIOS
GLES = 1

else ifneq (,$(findstring ios,$(platform)))
   TARGET := $(TARGET_NAME)_libretro_ios.dylib
   GLES := 1
   SHARED := -dynamiclib
   GL_LIB := -framework OpenGLES

ifeq ($(IOSSDK),)
   IOSSDK := $(shell xcodebuild -version -sdk iphoneos Path)
endif

# A device with Metal has a 64-bit CPU
ifeq ($(platform),ios-arm64)
   HAVE_METAL ?= 1
   CC = clang -arch arm64 -isysroot $(IOSSDK)
else
   CC = clang -arch armv7 -isysroot $(IOSSDK)
endif
   DEFINES += -DIOS -DHAVE_OPENGLES2
   CFLAGS += $(DEFINES)
ifeq ($(platform),ios9)
   CC +=  -miphoneos-version-min=8.0
   CFLAGS += -miphoneos-version-min=8.0
else
   CC +=  -miphoneos-version-min=5.0
   CFLAGS += -miphoneos-version-min=5.0
endif

else ifeq ($(platform), tvos-arm64)
   TARGET := $(TARGET_NAME)_libretro_tvos.dylib
   GLES := 1
   HAVE_METAL ?= 1
   SHARED := -dynamiclib
   GL_LIB := -framework OpenGLES

ifeq ($(IOSSDK),)
   IOSSDK := $(shell xcodebuild -version -sdk appletvos Path)
endif

   CC = clang -arch arm64 -isysroot $(IOSSDK)

   DEFINES += -DIOS -DTVOS -DHAVE_OPENGLES2
   CFLAGS += $(DEFINES)
   CC +=  -mappletvos-version-min=11.0
   CFLAGS += -mappletvos-version-min=11.0

else ifneq (,$(findstring qnx,$(platform)))
   TARGET := $(TARGET_NAME)_libretro_$(platform).so
   fpic := -fPIC
   SHARED := -lm -shared -Wl,-version-script=link.T -Wl,-no-undefined
	CC = qcc -Vgcc_ntoarmv7le_cpp
   AR = QCC -Vgcc_ntoarmv7le
   GLES = 1
   LIBS :=

else ifeq ($(platform), emscripten)
   TARGET := $(TARGET_NAME)_libretro_$(platform).bc
   CFLAGS   += -DHAVE_OPENGLES2
   STATIC_LINKING=1
   GLES := 1

else ifneq (,$(findstring webos,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.so
   fpic := -fPIC
   SHARED := -shared -Wl,--version-script=link.T -Wl,--no-undefined
   GLES := 1
   CFLAGS   += -DHAVE_OPENGLES2
   ifeq (,$(findstring aarch64,$(CROSS_COMPILE)))
      CFLAGS += -mfpu=neon
      HAVE_NEON = 1
   endif
   HAVE_VULKAN = 0

# Nintendo Switch, and the Switch 2 after it. The deko3d renderer is there
# where the SDK has the header. The library is RetroArch's: in one without
# it the core draws with OpenGL.
else ifeq ($(platform), libnx)
   include $(DEVKITPRO)/libnx/switch_rules
   TARGET := $(TARGET_NAME)_libretro_$(platform).a
   fpic := -fPIE
   STATIC_LINKING=1
   HAVE_DEKO3D ?= $(if $(wildcard $(LIBNX)/include/deko3d.h),1,0)

   CFLAGS += -march=armv8-a+crc -mtune=cortex-a57 -mtp=soft -mcpu=cortex-a57+crc+fp+simd \
             -ffunction-sections -fdata-sections -ftls-model=local-exec \
             -specs=$(LIBNX)/switch.specs
   CFLAGS += -D__SWITCH__ -DSWITCH=1 -DHAVE_LIBNX=1
   INCFLAGS += -I$(PORTLIBS)/include -I$(LIBNX)/include

else ifeq ($(platform), libounce)
   include $(DEVKITPRO)/libounce/switch2_rules
   TARGET := $(TARGET_NAME)_libretro_$(platform).elf
   TARGET_NRO := $(TARGET:.elf=.nro)

   fpic := -fPIC
   SHARED :=  -shared -Wl,-version-script=link.T -Wl,-no-undefined
   GLES := 1

   CFLAGS += $(CPPFLAGS) -DHAVE_LIBNX=1
   INCFLAGS += -I$(DEVKITPRO)/portlibs/switch2/include -I$(LIBNX)/include/

   LDFLAGS += -Wl,-soname,$(TARGET_NRO)
   HAVE_NEON = 1
   HAVE_DEKO3D ?= $(if $(wildcard $(LIBNX)/include/drako3d.h),1,0)

# Windows MSVC 2010 x64
else ifeq ($(platform), windows_msvc2010_x64)
	CC  = cl.exe

PATH := $(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../../VC/bin/amd64"):$(PATH)
PATH := $(PATH):$(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../IDE")
LIB := $(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../../VC/lib/amd64")
INCLUDE := $(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../../VC/include")

WindowsSdkDir := $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.0A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')lib/x64
WindowsSdkDir ?= $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.1A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')lib/x64

WindowsSdkDirInc := $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.0A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')Include
WindowsSdkDirInc ?= $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.1A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')Include


INCFLAGS_PLATFORM = -I"$(WindowsSdkDirInc)"
export INCLUDE := $(INCLUDE)
export LIB := $(LIB);$(WindowsSdkDir)
TARGET := $(TARGET_NAME)_libretro.dll
PSS_STYLE :=2
LDFLAGS += -DLL
LIBS =
GL_LIB = opengl32.lib
# Windows MSVC 2010 x86
else ifeq ($(platform), windows_msvc2010_x86)
	CC  = cl.exe

PATH := $(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../../VC/bin"):$(PATH)
PATH := $(PATH):$(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../IDE")
LIB := $(shell IFS=$$'\n'; cygpath -w "$(VS100COMNTOOLS)../../VC/lib")
INCLUDE := $(shell IFS=$$'\n'; cygpath "$(VS100COMNTOOLS)../../VC/include")

WindowsSdkDir := $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.0A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')lib
WindowsSdkDir ?= $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.1A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')lib

WindowsSdkDirInc := $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.0A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')Include
WindowsSdkDirInc ?= $(shell reg query "HKLM\SOFTWARE\Microsoft\Microsoft SDKs\Windows\v7.1A" -v "InstallationFolder" | grep -o '[A-Z]:\\.*')Include


INCFLAGS_PLATFORM = -I"$(WindowsSdkDirInc)"
export INCLUDE := $(INCLUDE)
export LIB := $(LIB);$(WindowsSdkDir)
TARGET := $(TARGET_NAME)_libretro.dll
PSS_STYLE :=2
LDFLAGS += -DLL
LIBS =
GL_LIB = opengl32.lib

# Windows MSVC 2005 x86
else ifeq ($(platform), windows_msvc2005_x86)
	CC  = cl.exe

PATH := $(shell IFS=$$'\n'; cygpath "$(VS80COMNTOOLS)../../VC/bin"):$(PATH)
PATH := $(PATH):$(shell IFS=$$'\n'; cygpath "$(VS80COMNTOOLS)../IDE")
INCLUDE := $(shell IFS=$$'\n'; cygpath "$(VS80COMNTOOLS)../../VC/include")
LIB := $(shell IFS=$$'\n'; cygpath -w "$(VS80COMNTOOLS)../../VC/lib")
BIN := $(shell IFS=$$'\n'; cygpath "$(VS80COMNTOOLS)../../VC/bin")

WindowsSdkDir := $(INETSDK)

export INCLUDE := $(INCLUDE);$(INETSDK)/Include;libretro-common/include/compat/msvc
export LIB := $(LIB);$(WindowsSdkDir);$(INETSDK)/Lib
TARGET := $(TARGET_NAME)_libretro.dll
PSS_STYLE :=2
LDFLAGS += -DLL
CFLAGS += -D_CRT_SECURE_NO_DEPRECATE

# Windows
else
   TARGET := $(TARGET_NAME)_libretro.dll
   SHARED := -shared -static-libgcc -s -Wl,--version-script=link.T -Wl,--no-undefined
   GL_LIB := -L. -lopengl32
   HAVE_VULKAN := 1
   HAVE_D3D9 := 1
   HAVE_D3D11 := 1
   HAVE_D3D12 := 1
endif

ifeq ($(DEBUG), 1)
   CFLAGS += -O0 -g
else
   CFLAGS += -O2 -DNDEBUG
endif

CORE_DIR := .

include Makefile.common

ifeq ($(C89_BUILD), 1)
   CFLAGS += -std=c89 -ansi -D_GNU_SOURCE -pedantic -Werror=pedantic -Wno-long-long \
             -Wno-variadic-macros -Werror=declaration-after-statement \
             -Werror=implicit-function-declaration \
             -include libretro-common/include/compat/mingw_math.h
endif

OBJECTS := $(SOURCES_C:.c=.o)

CFLAGS += -Wall $(fpic) $(COREDEFINES)
CFLAGS += $(INCFLAGS) $(INCFLAGS_PLATFORM)

ifeq ($(GLES), 1)
   CFLAGS += -DHAVE_OPENGLES -DHAVE_OPENGLES2
ifneq (,$(findstring ios,$(platform))$(findstring tvos,$(platform)))
   LIBS += $(GL_LIB)
else
   LIBS += -lGLESv2
endif
else
   LIBS += $(GL_LIB)
endif

ifeq (,$(findstring msvc,$(platform)))
LIBS += -lm
# Metal's objects are used through the Objective-C runtime alone
ifeq ($(HAVE_METAL),1)
   LIBS += -lobjc
endif
endif

OBJOUT   = -o
LINKOUT  = -o 

ifneq (,$(findstring msvc,$(platform)))
	OBJOUT = -Fo
	LINKOUT = -out:
	LD = link.exe
else
	LD = $(CC)
endif

# What each file includes, written by the compiler: without it a changed
# header leaves object files that do not agree on a struct.
ifeq (,$(findstring msvc,$(platform))$(findstring qnx,$(platform)))
DEPFLAGS = -MMD -MP
endif

%.o: %.c Makefile Makefile.common
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $(OBJOUT)$@ $<

ifeq ($(platform), theos_ios)
COMMON_FLAGS := -DIOS $(COMMON_DEFINES) $(INCFLAGS) -I$(THEOS_INCLUDE_PATH) -Wno-error
$(LIBRARY_NAME)_CFLAGS += $(CFLAGS) $(COMMON_FLAGS)
${LIBRARY_NAME}_FILES = $(SOURCES_C)
${LIBRARY_NAME}_FRAMEWORKS = OpenGLES
include $(THEOS_MAKE_PATH)/library.mk
else
all: $(TARGET)

ifeq ($(platform), libounce)
all: $(TARGET_NRO)
endif

$(TARGET): $(OBJECTS)
ifeq ($(STATIC_LINKING),1)
	$(AR) rcs $@ $(OBJECTS)
else
	$(LD) $(fpic) $(SHARED) $(LINKOUT)$@ $(OBJECTS) $(LDFLAGS) $(LIBS)
endif

clean:
	rm -f $(OBJECTS) $(OBJECTS:.o=.d) $(TARGET) $(TARGET_NRO)

.PHONY: clean
endif

# After the first target, which is the one that make builds
-include $(OBJECTS:.o=.d)
