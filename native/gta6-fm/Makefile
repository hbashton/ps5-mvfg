SDK     ?= $(PS5_PAYLOAD_SDK)
ifeq ($(SDK),)
SDK     := /home/sam/PS5_PayloadSDK
endif
CC      := $(SDK)/bin/prospero-clang
CXX     := $(SDK)/bin/prospero-clang++
CFLAGS  := -target x86_64-sie-ps5 -O2 -Wall -Wextra -Wno-unused-parameter
CXXFLAGS := $(CFLAGS) -std=c++17 -fexceptions -frtti -ffunction-sections -fdata-sections -DBELL_DISABLE_FMT

OUT     := gta6fm.elf
SPOTIFY_BUILD := build/spotify
SPOTIFY_DEPS := $(SPOTIFY_BUILD)/.deps.stamp
MDNSSVC := third_party/cspot/cspot/bell/external/mdnssvc
MBEDTLS_VERSION := 3.6.4
SPOTIFY_INCLUDES := \
	-Ithird_party/cspot/cspot/include \
	-Ithird_party/cspot/generated \
	-Ithird_party/cspot/cspot/bell/main/io/include \
	-Ithird_party/cspot/cspot/bell/main/utilities/include \
	-Ithird_party/cspot/cspot/bell/main/platform \
	-Ithird_party/cspot/cspot/bell/external/nanopb \
	-Ithird_party/cspot/cspot/bell/external/nlohmann_json/include \
	-Ithird_party/cspot/cspot/bell/external/tremor \
	-Ithird_party/cspot/cspot/bell/external/civetweb/include \
	-Ithird_party/spot5-home \
	-I.deps/spotify/mbedtls-$(MBEDTLS_VERSION)/include
SPOTIFY_OBJECTS := $(SPOTIFY_BUILD)/spotify_provider.o \
	$(SPOTIFY_BUILD)/spotify_pairing.o \
	$(SPOTIFY_BUILD)/spot5_home.o \
	$(SPOTIFY_BUILD)/mdns_helper_blob.o

.PHONY: spotify-deps
spotify-deps: $(SPOTIFY_DEPS)

$(SPOTIFY_DEPS): build-spotify-deps.sh $(wildcard third_party/cspot/cspot/src/*.cpp) \
	$(wildcard third_party/cspot/cspot/bell/main/io/*.cpp) \
	$(wildcard third_party/cspot/cspot/bell/main/utilities/*.cpp) \
	$(wildcard third_party/cspot/generated/protobuf/*.pb.c) \
	$(wildcard third_party/cspot/cspot/bell/external/tremor/*.c) \
	src/player/spotify_core.hpp
	SDK="$(SDK)" CC="$(CC)" CXX="$(CXX)" bash build-spotify-deps.sh
	@mkdir -p $(SPOTIFY_BUILD)
	@touch $@

$(SPOTIFY_BUILD)/libcspot.a $(SPOTIFY_BUILD)/libmbedtls.a: $(SPOTIFY_DEPS)
	@test -f $@

$(SPOTIFY_BUILD)/spotify_provider.o: src/player/spotify_provider.cpp src/player/spotify_provider.h \
		src/player/spotify_core.hpp src/player/spotify/spotify_pairing.hpp \
		third_party/spot5-home/service/home.hpp $(SPOTIFY_DEPS)
	$(CXX) $(CXXFLAGS) $(SPOTIFY_INCLUDES) -Isrc/player/spotify -c $< -o $@

$(SPOTIFY_BUILD)/spotify_pairing.o: src/player/spotify/spotify_pairing.cpp \
		src/player/spotify/spotify_pairing.hpp $(SPOTIFY_DEPS)
	$(CXX) $(CXXFLAGS) $(SPOTIFY_INCLUDES) -Isrc/player/spotify -c $< -o $@

$(SPOTIFY_BUILD)/spot5_home.o: third_party/spot5-home/service/home.cpp \
		third_party/spot5-home/service/home.hpp $(SPOTIFY_DEPS)
	$(CXX) $(CXXFLAGS) $(SPOTIFY_INCLUDES) -c $< -o $@

src/svc/mdns_helper.elf: src/player/spotify/mdns_helper.c \
		$(MDNSSVC)/mdns.c $(MDNSSVC)/mdnsd.c
	$(CC) $(CFLAGS) -I$(MDNSSVC) -o $@ $^ -lpthread

$(SPOTIFY_BUILD)/mdns_helper_blob.o: src/player/spotify/mdns_helper_blob.S src/svc/mdns_helper.elf
	$(CC) $(CFLAGS) -c $< -o $@

.PHONY: all clean

all: $(OUT)

# 1. Build overlay ELF (injected into SceShellUI for Now Playing display)
src/svc/shellui_overlay.elf: src/svc/shellui_overlay.c src/svc/shellui_overlay.h
	$(CC) $(CFLAGS) -fPIC -nostartfiles -Wl,-e,_start \
		-o $@ $< -lkernel_sys -lmonosgen-2.0

# 2. Build radio service ELF (speaker output + overlay)
src/svc/radio_svc.elf: src/svc/radio_svc.c src/svc/shellui_inject.c src/svc/overlay_elf.S src/svc/shellui_overlay.elf
	cd src/svc && $(CC) $(CFLAGS) -o radio_svc.elf \
		radio_svc.c shellui_inject.c overlay_elf.S \
		-lkernel_sys -lpthread

# 3. Build main radio player ELF (embeds the service ELF)
$(OUT): src/player/radio.c src/player/decoders.c src/player/stream.c src/player/game.c \
        src/player/gpu_overlay.c src/player/cover_art.c \
        src/player/fm_bridge.h ../fm_bridge.h ../m3b2/alloc_shared.h \
        src/svc/svc_inject.c src/svc/radio_svc.elf $(SPOTIFY_OBJECTS) \
		$(SPOTIFY_BUILD)/libcspot.a $(SPOTIFY_BUILD)/libmbedtls.a
	$(CC) $(CFLAGS) \
		-Isrc/player -Isrc/svc -Isrc/third_party \
		-DVR_SVC_ELF='"src/svc/radio_svc.elf"' \
		-o $@ \
		src/player/radio.c src/player/decoders.c src/player/stream.c src/player/game.c \
		src/player/gpu_overlay.c src/player/cover_art.c \
		src/svc/svc_inject.c \
		$(SPOTIFY_OBJECTS) \
		-Wl,--start-group $(SPOTIFY_BUILD)/libcspot.a $(SPOTIFY_BUILD)/libmbedtls.a \
			$(SDK)/target/lib/libc++.a $(SDK)/target/lib/libc++abi.a $(SDK)/target/lib/libunwind.a \
		-Wl,--end-group -lkernel_sys -lpthread -lkernel -lm

$(OUT): | spotify-deps src/svc/mdns_helper.elf

HAIR_SCAN := hair_scan.elf
# 4. Build hair scanner tool (standalone, for ped structure research)
$(HAIR_SCAN): src/tools/hair_scan.c
	$(CC) $(CFLAGS) -o $@ $< -lkernel_sys -lkernel

.PHONY: hair
hair: $(HAIR_SCAN)

.PHONY: send-hair
send-hair: $(HAIR_SCAN)
	@echo "Sending $(HAIR_SCAN) to $(PS5_IP):$(PS5_PORT)..."
	@python3 -c "\
import socket; \
f=open('$(HAIR_SCAN)','rb'); d=f.read(); f.close(); \
s=socket.socket(socket.AF_INET,socket.SOCK_STREAM); \
s.settimeout(10); s.connect(('$(PS5_IP)',$(PS5_PORT))); \
s.sendall(d); s.shutdown(socket.SHUT_WR); \
print(f'Sent {len(d)} bytes to $(PS5_IP):$(PS5_PORT)'); \
s.close()"

clean:
	rm -f $(OUT) $(HAIR_SCAN) src/svc/shellui_overlay.elf src/svc/radio_svc.elf src/svc/mdns_helper.elf
	rm -rf $(SPOTIFY_BUILD)

# Send to PS5 (set PS5_IP, default 10.0.0.196, port 9021)
PS5_IP  ?= 10.0.0.196
PS5_PORT ?= 9021

.PHONY: send
send: $(OUT)
	@echo "Sending $(OUT) to $(PS5_IP):$(PS5_PORT)..."
	@python3 -c "\
import socket; \
f=open('$(OUT)','rb'); d=f.read(); f.close(); \
s=socket.socket(socket.AF_INET,socket.SOCK_STREAM); \
s.settimeout(10); s.connect(('$(PS5_IP)',$(PS5_PORT))); \
s.sendall(d); s.shutdown(socket.SHUT_WR); \
print(f'Sent {len(d)} bytes to $(PS5_IP):$(PS5_PORT)'); \
s.close()"
