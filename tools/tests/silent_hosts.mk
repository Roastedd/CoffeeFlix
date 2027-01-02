# make -f desktop.mk -f tools/tests/silent_hosts.mk BUILD=build-desktop silent-hosts-tests && python3 tools/tests/silent_hosts.py
silent-hosts-tests: $(BUILD)/silent-hosts-test
$(BUILD)/silent-hosts-test: tools/tests/silent_hosts_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: silent-hosts-tests
