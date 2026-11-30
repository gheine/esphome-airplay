ALAC_DIR := ../../components/airplay_alac
ALAC_SRC ?=
BUILD := build

CXX ?= g++
CC ?= cc
# AddressSanitizer turns a decoder write past its buffers into a test failure
SANITIZE := -fsanitize=address -fno-omit-frame-pointer
CFLAGS := -O2 -Wall $(SANITIZE) -I$(ALAC_DIR)
CXXFLAGS := -O2 -Wall -std=c++17 $(SANITIZE) -I$(ALAC_DIR)

DECODER_C := $(wildcard $(ALAC_DIR)/*.c)
DECODER_CPP := $(wildcard $(ALAC_DIR)/*.cpp)
DECODER_OBJ := $(patsubst $(ALAC_DIR)/%.c,$(BUILD)/%.o,$(DECODER_C)) \
               $(patsubst $(ALAC_DIR)/%.cpp,$(BUILD)/%.o,$(DECODER_CPP))

FIXTURE_PACKETS := fixtures/sine_packets.bin
FIXTURE_PCM := fixtures/sine_pcm.bin

.PHONY: test fixture clean

test: $(BUILD)/test_alac
	$(BUILD)/test_alac $(FIXTURE_PACKETS) $(FIXTURE_PCM)

$(BUILD)/test_alac: test_alac.cpp fixture_format.h $(DECODER_OBJ)
	$(CXX) $(CXXFLAGS) -o $@ test_alac.cpp $(DECODER_OBJ)

$(BUILD)/%.o: $(ALAC_DIR)/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/%.o: $(ALAC_DIR)/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# Regenerates the committed fixture with Apple's reference encoder: ALAC_SRC=<philippe44/alac checkout>/codec
ENCODER_C := ALACBitUtilities EndianPortable ag_dec ag_enc dp_enc matrix_enc

fixture: | $(BUILD)
	@test -n "$(ALAC_SRC)" || { echo "Set ALAC_SRC to the codec/ directory of a philippe44/alac checkout"; exit 1; }
	mkdir -p $(BUILD)/encoder
	for f in $(ENCODER_C); do $(CC) -O2 -I$(ALAC_SRC) -c -o $(BUILD)/encoder/$$f.o $(ALAC_SRC)/$$f.c || exit 1; done
	$(CXX) -O2 -std=c++17 -I$(ALAC_SRC) -o $(BUILD)/gen_fixture gen_fixture.cpp $(ALAC_SRC)/ALACEncoder.cpp \
		$(BUILD)/encoder/*.o
	$(BUILD)/gen_fixture $(FIXTURE_PACKETS) $(FIXTURE_PCM)

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)
