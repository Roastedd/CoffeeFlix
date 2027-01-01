# make -f desktop.mk -f tools/tests/yt_load.mk BUILD=build-desktop yt-load-tests && python3 tools/tests/yt_load.py
yt-load-tests: $(BUILD)/yt-load-test
$(BUILD)/yt-load-test: tools/tests/yt_load_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: yt-load-tests
