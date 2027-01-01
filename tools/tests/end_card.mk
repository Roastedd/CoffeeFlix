# make -f desktop.mk -f tools/tests/end_card.mk BUILD=build-desktop end-card-tests && python3 tools/tests/end_card.py
end-card-tests: $(BUILD)/end-card-test
$(BUILD)/end-card-test: tools/tests/end_card_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: end-card-tests
