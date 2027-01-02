# make -f desktop.mk -f tools/tests/held_guard.mk BUILD=build-desktop held-guard-tests && build-desktop/held-guard-test
held-guard-tests: $(BUILD)/held-guard-test
$(BUILD)/held-guard-test: tools/tests/held_guard_test.cpp $(BUILD)/src/core/input.o
	$(CXX) $(CXXFLAGS) -o $@ $^
.PHONY: held-guard-tests
