# Run from the repository root on Apple silicon with Xcode selected.
runtime := Swiftmony/Runtime
out := build/tests
sources := $(wildcard $(runtime)/Arm64/*.c $(runtime)/*/*.cpp $(runtime)/*/*.mm Tests/*.cpp)
objects := $(addprefix $(out)/,$(addsuffix .o,$(sources)))
common := -I$(runtime) -fblocks -O2 -Wall -MMD -MP
frameworks := AudioToolbox CoreGraphics OpenGL Foundation Security CoreVideo VideoToolbox CoreMedia

.PHONY: test
test: $(out)/kernel-tests $(out)/graphics-tests
	@test -f "$(FIRMWARE)/system.img" || { echo "Set FIRMWARE to the folder containing system.img"; exit 1; }
	@$(out)/graphics-tests
	@$< "$(FIRMWARE)"

$(out)/graphics-tests: $(out)/Tests/Drivers/GraphicsTests.cpp.o
	clang++ $< -o $@

$(out)/kernel-tests: $(objects)
	clang++ $^ $(addprefix -framework ,$(frameworks)) -lAppleArchive -lz -o $@

$(out)/%.o: %
	@mkdir -p $(@D)
	$(if $(filter %.c,$<),clang -std=gnu17,clang++ -std=gnu++20) $(if $(filter %.mm,$<),-fobjc-arc) $(common) -c $< -o $@

-include $(objects:.o=.d) $(out)/Tests/Drivers/GraphicsTests.cpp.d
