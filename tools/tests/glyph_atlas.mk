# make -f desktop.mk -f tools/tests/glyph_atlas.mk BUILD=build-desktop glyph-atlas-tests && SDL_VIDEODRIVER=dummy build-desktop/glyph-atlas-test
glyph-atlas-tests: $(BUILD)/glyph-atlas-test
$(BUILD)/glyph-atlas-test: tools/tests/glyph_atlas_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: glyph-atlas-tests
