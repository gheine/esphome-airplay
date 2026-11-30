RAOP_DIR := ../../components/airplay_raop
BUILD := build

CXX ?= g++
CC ?= cc
# AddressSanitizer turns a read past the message into a test failure
SANITIZE := -fsanitize=address,undefined -fno-omit-frame-pointer
# macOS deprecates sprintf, which the vendored parser uses with a bounded format
CFLAGS := -O1 -g -Wall -Wno-deprecated-declarations $(SANITIZE) -I$(RAOP_DIR)
CXXFLAGS := -O1 -g -Wall -std=c++17 $(SANITIZE) -I$(RAOP_DIR)

.PHONY: test clean

test: $(BUILD)/test_dmap
	$(BUILD)/test_dmap

$(BUILD)/test_dmap: test_dmap.cpp $(BUILD)/dmap_parser.o
	$(CXX) $(CXXFLAGS) -o $@ test_dmap.cpp $(BUILD)/dmap_parser.o

$(BUILD)/dmap_parser.o: $(RAOP_DIR)/dmap_parser.c $(RAOP_DIR)/dmap_parser.h | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)
