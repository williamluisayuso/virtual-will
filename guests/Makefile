# Builds the bare-metal test guests into ../bin/guests/*.bin. No downloads, no
# host libraries: freestanding 32-bit code linked at the address it is loaded at.
export PATH := /c/msys64/ucrt64/bin:$(PATH)
OUT := ../bin/guests
OBJ := ../build/guests
# The top-level Makefile exports temp paths relative to its own folder.
$(shell mkdir -p ../build/tmp $(OBJ) $(OUT))
export TMP := ../build/tmp
export TEMP := ../build/tmp
export TMPDIR := ../build/tmp

CXX := g++
# general-regs-only: interrupt handlers do not save SSE/x87 state.
CXXFLAGS := -m32 -std=c++20 -Os -Wall -Wextra -Werror -ffreestanding -mgeneral-regs-only \
  -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-stack-protector \
  -fno-asynchronous-unwind-tables -fno-ident -mno-stack-arg-probe \
  -fno-tree-loop-distribute-patterns
HEADERS := $(wildcard *.h)
GUESTS := hello selftest echo triplefault

all: $(GUESTS:%=$(OUT)/%.bin)
.PHONY: all
.SECONDARY:

# start.o goes first only for readability; link.ld is what puts it at byte 0.
$(OBJ)/hello.exe: $(OBJ)/start.o $(OBJ)/hello.o
$(OBJ)/triplefault.exe: $(OBJ)/start.o $(OBJ)/triplefault.o
$(OBJ)/echo.exe: $(OBJ)/start.o $(OBJ)/isr.o $(OBJ)/interrupts.o $(OBJ)/echo.o
$(OBJ)/selftest.exe: $(OBJ)/start.o $(OBJ)/isr.o $(OBJ)/interrupts.o \
  $(OBJ)/longmode.o $(OBJ)/virtio.o $(OBJ)/selftest.o

$(OBJ)/%.exe: link.ld
	ld -m i386pe --image-base 0 -T link.ld -o $@ $(filter %.o,$^)
$(OUT)/%.bin: $(OBJ)/%.exe
	objcopy -O binary -j .text $< $@
$(OBJ)/%.o: %.cpp $(HEADERS) Makefile
	$(CXX) $(CXXFLAGS) -c -o $@ $<
$(OBJ)/%.o: %.S Makefile
	$(CXX) -m32 -c -o $@ $<
