# make -f desktop.mk -f tools/tests/jpeg_exif32.mk BUILD=build-desktop jpeg-exif32-tests && build-desktop/jpeg-exif32-test
jpeg-exif32-tests: $(BUILD)/jpeg-exif32-test
$(BUILD)/jpeg-exif32-test: tools/tests/jpeg_exif32_test.cpp src/gfx/jpeg_tools.cpp src/gfx/jpeg_tools.hpp
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)
.PHONY: jpeg-exif32-tests
