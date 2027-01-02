# make -f desktop.mk -f tools/tests/exit.mk exit-tests   (builds; tools/tests/exit.py runs it)
exit-tests: $(BUILD)/exit-test
$(BUILD)/exit-test: tools/tests/exit_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
# (the watchdog alone, with a platform and a log of its own that never answer)
exit-tests: $(BUILD)/exit-watchdog-test
$(BUILD)/exit-watchdog-test: tools/tests/exit_watchdog_test.cpp src/app/exit_watchdog.cpp
	$(CXX) $(CXXFLAGS) -o $@ $^
.PHONY: exit-tests
