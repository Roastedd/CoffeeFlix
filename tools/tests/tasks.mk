# make -f desktop.mk -f tools/tests/tasks.mk BUILD=build-desktop tasks-tests
tasks-tests: $(BUILD)/tasks-test
	SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy $(BUILD)/tasks-test
$(BUILD)/tasks-test: tools/tests/tasks_test.cpp $(filter-out $(BUILD)/src/main.o,$(OBJS))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)
.PHONY: tasks-tests
