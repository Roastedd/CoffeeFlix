# make -f desktop.mk -f tools/tests/subtitle_default.mk subtitle-default-tests
# Makes its fixtures with the ffmpeg command (FFMPEG=/path/to/ffmpeg to pick one) in $(BUILD)/subtitle-default-fixtures.
subtitle-default-tests: $(BUILD)/subtitle-default-test
	@mkdir -p $(BUILD)/subtitle-default-fixtures
	SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy $(BUILD)/subtitle-default-test $(BUILD)/subtitle-default-fixtures
$(BUILD)/subtitle-default-test: tools/tests/subtitle_default_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: subtitle-default-tests
