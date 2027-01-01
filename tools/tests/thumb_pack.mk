# make -f desktop.mk -f tools/tests/thumb_pack.mk BUILD=<dir> thumb-pack-tests && COFFEEFLIX_DATA=$(mktemp -d) <dir>/thumb-pack-test
thumb-pack-tests: $(BUILD)/thumb-pack-test
$(BUILD)/thumb-pack-test: tools/tests/thumb_pack_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: thumb-pack-tests
