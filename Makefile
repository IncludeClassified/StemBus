CXX ?= c++
AR ?= ar
CXXFLAGS ?= -O2 -Wall -Wextra
FLAGS = $(CXXFLAGS) -std=c++20 -UNDEBUG -pthread -Iinclude
BUILD ?= build
SOURCES = src/StemwiseMixer.cpp src/LateStemMixer.cpp src/NativeAudioOutputMultibusCallbackStage.cpp src/NativeAudioOutputFinalDeviceStage.cpp
OBJECTS = $(patsubst src/%.cpp,$(BUILD)/%.o,$(SOURCES))
TESTS = StemwiseMixerTest LateStemMixerTest LateStemMixControlMailboxTest SpscTaggedMultibusRingBufferTest NativeAudioOutputMultibusCallbackStageTest NativeAudioOutputFinalDeviceStageTest
HEADERS = $(shell find include -type f)
.PHONY: all check demo clean
all: $(BUILD)/libstemwise_mixer.a $(BUILD)/stemwise_mixer_demo
$(BUILD):
	mkdir -p $@
$(BUILD)/%.o: src/%.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(FLAGS) -c $< -o $@
$(BUILD)/libstemwise_mixer.a: $(OBJECTS)
	$(AR) rcs $@ $^
$(BUILD)/stemwise_mixer_demo: examples/native_mixer_demo.cpp $(BUILD)/libstemwise_mixer.a
	$(CXX) $(FLAGS) $< $(BUILD)/libstemwise_mixer.a -o $@
$(BUILD)/NativeAudioOutputMultibusCallbackStageTest: tests/NativeAudioOutputMultibusCallbackStageTest.cpp src/NativeAudioOutputMultibusCallbackStage.cpp src/LateStemMixer.cpp $(HEADERS) $(wildcard tests/*.h tests/*.inc) | $(BUILD)
	$(CXX) $(FLAGS) -DSTEMWISE_LATE_CONTROL_TEST_HOOKS tests/NativeAudioOutputMultibusCallbackStageTest.cpp src/NativeAudioOutputMultibusCallbackStage.cpp src/LateStemMixer.cpp -o $@
$(BUILD)/LateStemMixerTest: tests/LateStemMixerTest.cpp src/LateStemMixer.cpp $(HEADERS) $(wildcard tests/*.h tests/*.inc) | $(BUILD)
	$(CXX) $(FLAGS) -DSTEMWISE_MERGER_TEST_CAPTURE tests/LateStemMixerTest.cpp src/LateStemMixer.cpp -o $@
$(BUILD)/%Test: tests/%Test.cpp $(BUILD)/libstemwise_mixer.a $(wildcard tests/*.h tests/*.inc)
	$(CXX) $(FLAGS) $< $(BUILD)/libstemwise_mixer.a -o $@
check: all $(addprefix $(BUILD)/,$(TESTS))
	set -e; for test in $(TESTS); do $(BUILD)/$$test; done
	$(BUILD)/stemwise_mixer_demo $(BUILD)/demo-output
demo: all
	$(BUILD)/stemwise_mixer_demo $(BUILD)/demo-output
clean:
	rm -rf $(BUILD)
