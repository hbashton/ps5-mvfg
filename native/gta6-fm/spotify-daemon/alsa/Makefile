CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror -std=c11
LDFLAGS ?=
PKG_CONFIG ?= pkg-config
BUILD := build
PLUGIN := $(BUILD)/libasound_module_pcm_gta6fm.so
TEST := $(BUILD)/gta6fm_pcm_mock_test
ALSA_CFLAGS := $(shell $(PKG_CONFIG) --cflags alsa)
ALSA_LIBS := $(shell $(PKG_CONFIG) --libs alsa)

.PHONY: all test clean
all: $(PLUGIN)

$(BUILD):
	mkdir -p $@

$(PLUGIN): pcm_gta6fm.c pcm_flush.h | $(BUILD)
	$(CC) $(CFLAGS) -DPIC -fPIC -shared $(ALSA_CFLAGS) -o $@ $< $(LDFLAGS) $(ALSA_LIBS) -pthread

$(TEST): ../tests/gta6fm_pcm_mock_test.c pcm_flush.h | $(BUILD)
	$(CC) $(CFLAGS) $(ALSA_CFLAGS) -o $@ $< $(LDFLAGS) $(ALSA_LIBS) -pthread

test: $(PLUGIN) $(TEST)
	ALSA_CONFIG_PATH="$(CURDIR)/asound.conf" ALSA_PLUGIN_DIR="$(CURDIR)/$(BUILD)" $(TEST)

clean:
	rm -rf $(BUILD)
