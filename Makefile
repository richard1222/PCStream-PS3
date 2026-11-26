# StreamPS3 client (STRM00003) - PSL1GHT Makefile.
# Structure follows the pairing-test Makefile; differences:
#   - links libstreamps3_proto.a (session-1 moonlight-common-c +
#     enet + nanors + compat + PSA shim) for LiStartConnection();
#   - session.o is compiled with the session-1 moonlight flags
#     (compat header force-included, USE_MBEDTLS, gnu11) so its
#     view of the library matches the archive exactly;
#   - no --gc-sections: the proto archive's internal wiring is
#     callback-heavy, and binary size is not a constraint here.
PS3DEV ?= /opt/ps3sdk
PSL1GHT ?= $(PS3DEV)
export PS3DEV PSL1GHT
include $(PSL1GHT)/ppu_rules

TARGET := streamps3_client
# Public name (Rich, session 5). TITLE feeds PARAM.SFO only;
# APPID stays STRM00003 - the paired identity lives under it.
TITLE := PCStream-PS3
APPID := STRM00003
CONTENTID := UP0001-$(APPID)_00-STREAMPS3CLNT01
# v1.10 (session 13): project-local sfo.xml - identical to the
# SDK template except APP_VER 01.10 (ppu_rules would otherwise
# stamp the SDK's 01.00 on every build).
SFOXML := $(CURDIR)/sfo.xml
BUILDDIR := $(CURDIR)/build
PKGFILES := $(CURDIR)/package
M1 := $(CURDIR)/../m1

CPPFLAGS += -Isrc -I$(M1)/psa -I$(PORTLIBS)/include/SDL2 -I$(PORTLIBS)/include -I$(PORTLIBS)/include/freetype2 $(LIBPSL1GHT_INC)
CFLAGS += -std=gnu99 -O2 -Wall -Wextra $(MACHDEP)
CPPFLAGS += -MMD -MP
LDFLAGS += $(LIBPSL1GHT_LIB) -L$(PORTLIBS)/lib
LDLIBS := -lSDL2 -lfreetype -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lnet -lnetctl -lvdec -lgcm_sys -lrsx -lsysutil -lsysmodule -lio -laudio -lrt -llv2 -lpthread -lm
# Session 12: rsxfix/commands_repaired.o is the privately
# repaired librsx commands object (its rsxContextCallback
# trampoline carries the "memory" clobber the stock one
# lacks, so an emission straddling the command-buffer wrap
# can no longer be split by a stale production pointer -
# see rsxfix/README.txt and M1-SESSION12.md). It is listed
# FIRST so the linker takes its definitions from the object
# file and never pulls the stock member out of librsx.a;
# its symbol table is identical to the stock object's, so
# nothing else in the archive is affected. Provenance:
# rebuilt for the PPSSPP PS3 project (pinned PSL1GHT source
# commit dd4e8c9be744e3273d665c393fa6d97a87402e2e); the
# installed SDK's librsx.a was verified byte-identical to
# that project's repair baseline before reuse.
OBJECTS := $(CURDIR)/rsxfix/commands_repaired.o $(BUILDDIR)/main.o $(BUILDDIR)/ui.o $(BUILDDIR)/gamestream.o $(BUILDDIR)/gs_crypto.o $(BUILDDIR)/certstore.o $(BUILDDIR)/settings.o $(BUILDDIR)/wol.o $(BUILDDIR)/ps3vdec.o $(BUILDDIR)/vdecex.o $(BUILDDIR)/session.o $(BUILDDIR)/rsxpresent.o $(BUILDDIR)/fullscreen_vpo.o $(BUILDDIR)/fullscreen_fpo.o

.PHONY: all pkg
all: $(TARGET).self
pkg: $(TARGET).pkg

$(TARGET).elf: $(OBJECTS) Makefile
	$(CC) $(LDFLAGS) $(OBJECTS) $(M1)/libstreamps3_proto.a $(M1)/libopus.a $(LDLIBS) -o $@

PACKAGE_ASSETS := $(shell find $(PKGFILES) -type f 2>/dev/null)
$(TARGET).pkg: $(TARGET).self Makefile $(PACKAGE_ASSETS)

$(BUILDDIR)/%.o: src/%.c Makefile
	mkdir -p $(BUILDDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

# Session 7: fullscreen-quad shaders for the direct RSX
# presenter. cgcomp compiles the Cg sources; bin2s prints the
# embed assembly to stdout (symbols derive from the bare input
# filename, so both run with the build dir as cwd). The
# generated .s is assembled into the objects listed above;
# src/shaders/*.h declares the symbols for rsxpresent.c.
CGCOMP := $(PS3DEV)/bin/cgcomp
BIN2S := $(PS3DEV)/bin/bin2s

$(BUILDDIR)/fullscreen_vpo.s: src/shaders/fullscreen.vcg Makefile
	mkdir -p $(BUILDDIR)
	cd $(BUILDDIR) && $(CGCOMP) -v $(CURDIR)/src/shaders/fullscreen.vcg fullscreen.vpo && $(BIN2S) -a 64 fullscreen.vpo > fullscreen_vpo.s

$(BUILDDIR)/fullscreen_fpo.s: src/shaders/fullscreen.fcg Makefile
	mkdir -p $(BUILDDIR)
	cd $(BUILDDIR) && $(CGCOMP) -f $(CURDIR)/src/shaders/fullscreen.fcg fullscreen.fpo && $(BIN2S) -a 64 fullscreen.fpo > fullscreen_fpo.s

$(BUILDDIR)/fullscreen_vpo.o: $(BUILDDIR)/fullscreen_vpo.s
	$(CC) -c $< -o $@

$(BUILDDIR)/fullscreen_fpo.o: $(BUILDDIR)/fullscreen_fpo.s
	$(CC) -c $< -o $@

# Session glue: the only TU that includes Limelight.h. Built with
# the exact flags session 1 used for moonlight-common-c itself.
MLINCS := -I$(M1)/compat -I$(M1)/psa -I$(M1)/moonlight/src -I$(M1)/moonlight/enet/include -I$(M1)/moonlight/nanors -I$(M1)/moonlight/nanors/deps/obl -I$(M1)/opus-src/include -I$(PORTLIBS)/include -I$(PS3DEV)/ppu/include
$(BUILDDIR)/session.o: src/session.c Makefile
	mkdir -p $(BUILDDIR)
	$(CC) $(CPPFLAGS) -O2 -std=gnu11 -DUSE_MBEDTLS -include $(M1)/compat/ps3_compat.h $(MLINCS) $(MACHDEP) -c $< -o $@

-include $(OBJECTS:.o=.d)
