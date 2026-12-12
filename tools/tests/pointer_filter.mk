# make -f desktop.mk -f tools/tests/pointer_filter.mk pointer-filter-tests
pointer-filter-tests: $(BUILD)/pointer-filter-test
	$(BUILD)/pointer-filter-test
$(BUILD)/pointer-filter-test: tools/tests/pointer_filter_test.cpp src/core/pointer_filter.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $<
.PHONY: pointer-filter-tests
