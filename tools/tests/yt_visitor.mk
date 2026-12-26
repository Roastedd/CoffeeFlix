# make -f desktop.mk -f tools/tests/yt_visitor.mk BUILD=build-desktop yt-visitor-tests && python3 tools/tests/yt_visitor.py
yt-visitor-tests: $(BUILD)/yt-visitor-test
$(BUILD)/yt-visitor-test: tools/tests/yt_visitor_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: yt-visitor-tests
