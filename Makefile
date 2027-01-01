# Run from an MSYS2/Git Bash shell:  make            build bin/virtual-will.exe
#                                    make test       build and run all unit tests
#                                    make test-core  one suite (tests/test_core.cpp + src/core)
#                                    make guests     build guest test images
export PATH := /c/msys64/ucrt64/bin:$(PATH)
# GCC on Windows needs a writable temp folder, which MSYS2 make may not pass on.
$(shell mkdir -p build/tmp)
export TMP := build/tmp
export TEMP := build/tmp
export TMPDIR := build/tmp
CXX := g++
CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Werror -Iinclude -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0A00
LDFLAGS := -static
# WinHvPlatform is loaded at run time (src/core/whp_api.cpp), so it is not linked.
LDLIBS :=
COMPONENTS := core platform io net boot app ui audio
# Static libslirp and friends, from tools/get_libslirp.sh. Only src/net uses them.
SLIRP := third_party/ucrt64-pkgs/ucrt64
LDLIBS += -L$(SLIRP)/lib -lslirp -lglib-2.0 -lintl -liconv -lpcre2-8 -lws2_32 -liphlpapi \
  -lole32 -lwinmm -lshlwapi -luuid -latomic -lgdi32
# Replaces one libslirp function; see the top of src/net/user_net.cpp.
LDFLAGS += -Wl,--wrap=slirp_listen_wrap
HEADERS := $(wildcard include/vw/*.h) $(wildcard src/*/*.h)
obj = $(patsubst src/%.cpp,build/%.o,$(wildcard src/$(1)/*.cpp))
ALL_OBJ := $(foreach c,$(COMPONENTS) vm,$(call obj,$(c)))

.PHONY: all test guests clean $(addprefix test-,$(COMPONENTS))
all: bin/virtual-will.exe
bin/virtual-will.exe: $(ALL_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(LDFLAGS) -municode -o $@ $^ $(LDLIBS)
$(SLIRP)/lib/libslirp.a:
	@echo "libslirp is missing. Run: sh tools/get_libslirp.sh" && exit 1
build/net/%.o: CXXFLAGS += -isystem $(SLIRP)/include -isystem $(SLIRP)/include/glib-2.0 \
  -isystem $(SLIRP)/lib/glib-2.0/include -DLIBSLIRP_STATIC -DGLIB_STATIC_COMPILATION
build/net/user_net.o: | $(SLIRP)/lib/libslirp.a
build/%.o: src/%.cpp $(HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
EXTRA_io := build/core/memory.o
EXTRA_boot := build/core/memory.o
define suite
bin/test_$(1).exe: tests/test_$(1).cpp $(call obj,$(1)) $(EXTRA_$(1)) $(HEADERS) tests/check.h
	@mkdir -p bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $$@ tests/test_$(1).cpp $(call obj,$(1)) $(EXTRA_$(1)) $(LDLIBS)
test-$(1): bin/test_$(1).exe
	./bin/test_$(1).exe
endef
$(foreach c,$(COMPONENTS),$(eval $(call suite,$(c))))
# Records what a program plays, for tests/linux_boot.py sound
bin/listen.exe: tests/listen.cpp
	@mkdir -p bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $< -lole32 -luuid
test: bin/listen.exe $(addprefix test-,$(COMPONENTS))
guests:
	$(MAKE) -C guests
clean:
	rm -rf build bin
