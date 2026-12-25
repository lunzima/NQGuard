# SPDX-License-Identifier: LGPL-3.0-or-later
CC ?= gcc
CXX ?= g++
AR ?= ar
CFLAGS ?= -O2 -std=c99 -Wall -Wextra -Wno-unused-parameter -D_WIN32_WINNT=0x0601 -Icore
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -D_WIN32_WINNT=0x0601
BUILD := build

CORE_SRC := core/gpu.c core/smu.c core/wake.c
CORE_OBJ := $(patsubst core/%.c,$(BUILD)/core/%.o,$(CORE_SRC))
CORE_LIB := $(BUILD)/libnqguard_core.a
SERVICE_SRC := src/service.c src/config.c src/log.c
SERVICE_OBJ := $(patsubst src/%.c,$(BUILD)/%.o,$(SERVICE_SRC))
AGENT_SRC := src/agent.cpp src/lang.cpp

all: $(BUILD)/NQGuard.exe $(BUILD)/NQGuardAgent.exe $(BUILD)/navi33adj.exe runtime-files

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/core/%.o: core/%.c $(wildcard core/*.h) | $(BUILD)
	mkdir -p $(BUILD)/core
	$(CC) $(CFLAGS) -c $< -o $@

$(CORE_LIB): $(CORE_OBJ)
	$(AR) rcs $@ $^

$(BUILD)/NQGuard.exe: $(SERVICE_OBJ) $(CORE_LIB)
	$(CC) $(CFLAGS) -static -static-libgcc -o $@ $(SERVICE_OBJ) $(CORE_LIB) -ld3d11 -ldxgi -ldxguid -ladvapi32 -luser32

$(BUILD)/NQGuardAgent.exe: $(AGENT_SRC) $(wildcard src/*.h) | $(BUILD)
	$(CXX) $(CXXFLAGS) -municode -mwindows -static -static-libgcc -static-libstdc++ -o $@ $(AGENT_SRC) -lgdiplus -lole32 -luuid -luser32 -lgdi32 -ladvapi32 -lshell32

$(BUILD)/navi33adj.exe: tools/navi33adj/src/main.c $(CORE_LIB)
	$(CC) $(CFLAGS) -static -static-libgcc -o $@ $< $(CORE_LIB) -ld3d11 -ldxgi -ldxguid -ladvapi32

runtime-files: | $(BUILD)
	cp third_party/win32/inpoutx64.dll third_party/win32/WinRing0x64.dll third_party/win32/WinRing0x64.sys $(BUILD)/
	rm -rf $(BUILD)/assets/icons $(BUILD)/assets/lang
	mkdir -p $(BUILD)/assets/icons $(BUILD)/assets/lang
	cp assets/icons/*.png $(BUILD)/assets/icons/
	cp assets/lang/*.ini $(BUILD)/assets/lang/

clean:
	rm -f $(BUILD)/*.o $(BUILD)/*.a $(BUILD)/NQGuard.exe $(BUILD)/NQGuardAgent.exe $(BUILD)/navi33adj.exe $(BUILD)/inpoutx64.dll $(BUILD)/WinRing0x64.dll $(BUILD)/WinRing0x64.sys
	rm -rf $(BUILD)/core $(BUILD)/assets

.PHONY: all runtime-files clean
