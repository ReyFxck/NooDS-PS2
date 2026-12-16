CXX ?= g++

TARGETS := cartridge_io_test cartridge_io_ps2_test arm_alu_test scheduler_queue_test gpu_2d_math_test \
	gpu_3d_math_test thumb_alu_math_test thumb_dynarec_test gpu_color_test memory_page_cache_test r5900_carry_flags_test gpu_2d_capture_test cart_dma_test cart_dma_ps2_test gpu_3d_alpha_test spu_state_test core_budget_test spu_batch_test gpu_color_convert_test gpu_obj_order_test gpu_geometry_test gpu_geometry_ps2_test gpu_2d_text_test gpu_3d_render_test jit_code_arena_test ps2_lab_config_test

PROFILE_LEVEL ?= 2
CXXFLAGS := -O2 -Wall -Wextra -std=gnu++11 -fno-rtti \
	-DNOODS_PS2_PORTABLE_TEST -DNOODS_PROFILE -DNOODS_PROFILE_LEVEL=$(PROFILE_LEVEL) -ffunction-sections -fdata-sections -I../src
# PS2-specific tests that need NOODS_PS2 define it individually
LDFLAGS := -Wl,--gc-sections

.PHONY: all test clean check-production-gpu

all: $(TARGETS)

# Changes to header-only dynarec and rendering helpers must rebuild tests.
$(TARGETS): $(wildcard ../src/*.h ../src/ps2/*.h) $(wildcard *.h)

cartridge_io_test: cartridge_io_test.cpp ../src/cartridge.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

cartridge_io_ps2_test: cartridge_io_test.cpp ../src/cartridge.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -o $@

arm_alu_test: arm_alu_test.cpp ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -o $@

r5900_carry_flags_test: r5900_carry_flags_test.cpp ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -o $@

scheduler_queue_test: scheduler_queue_test.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

gpu_2d_capture_test: gpu_2d_capture_test.cpp $(wildcard ../src/*.cpp)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

cart_dma_test: cart_dma_test.cpp $(wildcard ../src/*.cpp)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

cart_dma_ps2_test: cart_dma_test.cpp $(wildcard ../src/*.cpp) ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

gpu_2d_math_test: gpu_2d_math_test.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

gpu_3d_alpha_test: gpu_3d_alpha_test.cpp $(wildcard ../src/*.cpp)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

gpu_3d_math_test: gpu_3d_math_test.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

thumb_alu_math_test: thumb_alu_math_test.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

thumb_dynarec_test: thumb_dynarec_test.cpp ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -o $@

gpu_color_test: gpu_color_test.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

memory_page_cache_test: memory_page_cache_test.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -o $@

spu_state_test: spu_state_test.cpp $(wildcard ../src/*.cpp)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

core_budget_test: core_budget_test.cpp $(wildcard ../src/*.cpp) ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

spu_batch_test: spu_batch_test.cpp $(wildcard ../src/*.cpp)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

gpu_color_convert_test: gpu_color_convert_test.cpp ../src/gpu_color.h
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

gpu_obj_order_test: gpu_obj_order_test.cpp ../src/gpu_2d_obj_order.h
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

gpu_geometry_test: gpu_geometry_test.cpp $(wildcard ../src/*.cpp)
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

gpu_geometry_ps2_test: gpu_geometry_test.cpp $(wildcard ../src/*.cpp) ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

gpu_2d_text_test: gpu_2d_text_test.cpp $(wildcard ../src/*.cpp) ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

gpu_3d_render_test: gpu_3d_render_test.cpp $(wildcard ../src/*.cpp) ../src/ps2/arm_alu.cpp
	$(CXX) $(CXXFLAGS) -DNOODS_PS2 $(filter %.cpp,$^) $(LDFLAGS) -pthread -o $@

jit_code_arena_test: jit_code_arena_test.cpp ../src/ps2/r5900_code_cache.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

ps2_lab_config_test: ps2_lab_config_test.cpp
	$(CXX) $(CXXFLAGS) $(filter %.cpp,$^) $(LDFLAGS) -o $@

# Do not enable portable-test members here: catch accidental references
# to reference-only renderer state before the real EE build starts.
check-production-gpu:
	$(CXX) -std=gnu++11 -DNOODS_PS2 -I../src -fsyntax-only ../src/gpu_2d.cpp ../src/gpu_3d_renderer.cpp
	$(CXX) -std=gnu++11 -DNOODS_PS2 -DNOODS_PROFILE -DNOODS_PROFILE_LEVEL=1 -I../src -fsyntax-only ../src/gpu_2d.cpp ../src/gpu_3d_renderer.cpp
	$(CXX) -std=gnu++11 -DNOODS_PS2 -DNOODS_PROFILE -DNOODS_PROFILE_LEVEL=2 -I../src -fsyntax-only ../src/gpu_2d.cpp ../src/gpu_3d_renderer.cpp

test: check-production-gpu $(TARGETS)
	./cartridge_io_test
	./cartridge_io_ps2_test
	./arm_alu_test
	./jit_code_arena_test
	./r5900_carry_flags_test
	./scheduler_queue_test
	./gpu_2d_math_test
	./gpu_2d_capture_test
	./cart_dma_test
	./cart_dma_ps2_test
	./gpu_3d_math_test
	./gpu_3d_alpha_test
	./thumb_alu_math_test
	./thumb_dynarec_test
	./gpu_color_test
	./memory_page_cache_test
	./spu_state_test
	./core_budget_test
	./spu_batch_test
	./gpu_color_convert_test
	./gpu_obj_order_test
	./gpu_geometry_test
	./gpu_geometry_ps2_test
	./gpu_2d_text_test
	./gpu_3d_render_test
	./ps2_lab_config_test
	python3 pcsx2_lab_test.py
	python3 pcsx2_native_test.py
	python3 pcsx2_suite_test.py
	python3 ps2_incremental_build_test.py
	python3 ps2_test_rom_test.py
	python3 export_native_benchmark_test.py
	python3 compare_ps2_profiles_test.py

clean:
	rm -f $(TARGETS) cartridge_io_test.nds cartridge_io_test.sav
