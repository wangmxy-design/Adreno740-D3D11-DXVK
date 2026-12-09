# Adreno 732 (UKE / SM7675) Pure-DXVK WDDM D3D11 UMD Build
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Supports BOTH:
#   - ARM64X hybrid (CC=aarch64-w64-mingw32-clang, EXTRA_FLAGS=-marm64x, UMD_NAME=adreno740_d3d11umd)
#   - x86 PE32 WOW64 (CC=i686-w64-mingw32-clang, EXTRA_LDFLAGS=-Wl,--kill-at, UMD_NAME=adreno740_d3d11umd_x86)

PREFIX ?= aarch64-w64-mingw32
BUILD_DIR ?= build
DXVK_PATH ?= /tmp/dxvk-umd
WDK_INC ?= /tmp/wdk/c/Include/10.0.26100.0
UMD_NAME ?= adreno740_d3d11umd
DEF_FILE ?= $(UMD_NAME).def
EXTRA_FLAGS ?=
EXTRA_LDFLAGS ?=

CC := $(PREFIX)-clang
CXX := $(PREFIX)-clang++
WINDRES := $(PREFIX)-windres
AR := llvm-ar
STRIP := llvm-strip
GLSLANG ?= glslangValidator
PYTHON ?= python3

GLSL_ARGS := --quiet --target-env vulkan1.3

DXVK_DEFINES := \
	VK_USE_PLATFORM_WIN32_KHR \
	DXBC_SPV_ENABLE_SM3 \
	DXBC_SPV_ENABLE_SM5 \
	DXBC_SPV_ENABLE_SPIRV \
	DXVK_BUILD_UMD \
	TRITON_BUILD_COMMON_TRANSLATION_LAYER

INCLUDES := \
	$(BUILD_DIR) \
	include/winddk \
	thirdparty/triton \
	$(DXVK_PATH) \
	$(DXVK_PATH)/include \
	$(DXVK_PATH)/include/vulkan/include \
	$(DXVK_PATH)/include/spirv/include \
	$(DXVK_PATH)/src/d3d11 \
	$(DXVK_PATH)/src/dxgi \
	$(DXVK_PATH)/src/dxvk \
	$(DXVK_PATH)/src/vulkan \
	$(DXVK_PATH)/src/util \
	$(BUILD_DIR)/src/dxvk/shaders \
	$(BUILD_DIR)/src/dxvk/hud/shaders \
	$(BUILD_DIR)/src/d3d11/shaders \
	$(DXVK_PATH)/subprojects/dxbc-spirv

WDK_ISYSTEM := \
	-idirafter $(WDK_INC)/um \
	-idirafter $(WDK_INC)/shared \
	-idirafter $(WDK_INC)/km

COMMON_FLAGS := -O2 -ffunction-sections -fdata-sections -Wno-unknown-pragmas -Wno-macro-redefined -Wno-ignored-attributes $(EXTRA_FLAGS) $(addprefix -I,$(INCLUDES)) $(WDK_ISYSTEM) $(addprefix -D,$(DXVK_DEFINES))
CFLAGS := -std=gnu17 $(COMMON_FLAGS)
CXXFLAGS := -std=gnu++17 $(COMMON_FLAGS)
LDFLAGS := -shared -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic -Wl,--gc-sections $(EXTRA_FLAGS) $(EXTRA_LDFLAGS) -lversion -lgdi32

DXVK_TARGET := $(UMD_NAME)-$(PREFIX)
DXVK_COMPILER := $(CC)
DXVK_COMPILER_VERSION := $(shell $(CC) --version | head -1)

UTIL_SRC := \
	src/util/util_env.cpp \
	src/util/util_string.cpp \
	src/util/util_file.cpp \
	src/util/util_flush.cpp \
	src/util/util_gdi.cpp \
	src/util/util_luid.cpp \
	src/util/util_matrix.cpp \
	src/util/util_shared_res.cpp \
	src/util/util_sleep.cpp \
	src/util/util_unmap.cpp \
	src/util/thread.cpp \
	src/util/com/com_destruction_notifier.cpp \
	src/util/com/com_guid.cpp \
	src/util/com/com_private_data.cpp \
	src/util/config/config.cpp \
	src/util/log/log.cpp \
	src/util/log/log_debug.cpp \
	src/util/sha1/sha1.c \
	src/util/sha1/sha1_util.cpp \
	src/util/sync/sync_recursive.cpp \
	src/util/sync/sync_scoped.cpp

SPIRV_SRC := \
	src/spirv/spirv_code_buffer.cpp

VK_COMMON_SRC := \
	src/vulkan/vulkan_loader.cpp \
	src/vulkan/vulkan_names.cpp

DXBC_SRC := \
	subprojects/dxbc-spirv/sm3/sm3_types.cpp \
	subprojects/dxbc-spirv/sm3/sm3_parser.cpp \
	subprojects/dxbc-spirv/sm3/sm3_disasm.cpp \
	subprojects/dxbc-spirv/sm3/sm3_converter.cpp \
	subprojects/dxbc-spirv/sm3/sm3_io_map.cpp \
	subprojects/dxbc-spirv/sm3/sm3_registers.cpp \
	subprojects/dxbc-spirv/sm3/sm3_resources.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_api.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_container.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_converter.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_disasm.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_interface.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_io_map.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_parser.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_registers.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_resources.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_signature.cpp \
	subprojects/dxbc-spirv/dxbc/dxbc_types.cpp \
	subprojects/dxbc-spirv/spirv/spirv_builder.cpp \
	subprojects/dxbc-spirv/spirv/spirv_mapping.cpp \
	subprojects/dxbc-spirv/ir/ir.cpp \
	subprojects/dxbc-spirv/ir/ir_builder.cpp \
	subprojects/dxbc-spirv/ir/ir_disasm.cpp \
	subprojects/dxbc-spirv/ir/ir_divergence.cpp \
	subprojects/dxbc-spirv/ir/ir_dominance.cpp \
	subprojects/dxbc-spirv/ir/ir_legalize.cpp \
	subprojects/dxbc-spirv/ir/ir_serialize.cpp \
	subprojects/dxbc-spirv/ir/ir_utils.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_arithmetic.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_buffer_indexing.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_buffer_kind.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_cfg_cleanup.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_cfg_convert.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_conditions.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_cse.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_derivative.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_descriptor_indexing.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_eval.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_function.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_lower_consume.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_lower_io.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_lower_min16.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_propagate_resource_types.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_propagate_types.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_remove_unused.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_scalarize.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_scratch.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_ssa.cpp \
	subprojects/dxbc-spirv/ir/passes/ir_pass_sync.cpp \
	subprojects/dxbc-spirv/util/util_float16.cpp \
	subprojects/dxbc-spirv/util/util_log.cpp \
	subprojects/dxbc-spirv/util/util_md5.cpp \
	subprojects/dxbc-spirv/util/util_swizzle.cpp

DXVK_SRC := \
	src/dxvk/dxvk_access.cpp \
	src/dxvk/dxvk_adapter.cpp \
	src/dxvk/dxvk_allocator.cpp \
	src/dxvk/dxvk_barrier.cpp \
	src/dxvk/dxvk_buffer.cpp \
	src/dxvk/dxvk_cmdlist.cpp \
	src/dxvk/dxvk_compute.cpp \
	src/dxvk/dxvk_constant_state.cpp \
	src/dxvk/dxvk_context.cpp \
	src/dxvk/dxvk_cs.cpp \
	src/dxvk/dxvk_descriptor_heap.cpp \
	src/dxvk/dxvk_descriptor_info.cpp \
	src/dxvk/dxvk_descriptor_pool.cpp \
	src/dxvk/dxvk_descriptor_worker.cpp \
	src/dxvk/dxvk_device.cpp \
	src/dxvk/dxvk_device_filter.cpp \
	src/dxvk/dxvk_device_info.cpp \
	src/dxvk/dxvk_fence.cpp \
	src/dxvk/dxvk_format.cpp \
	src/dxvk/dxvk_framebuffer.cpp \
	src/dxvk/dxvk_gpu_event.cpp \
	src/dxvk/dxvk_gpu_query.cpp \
	src/dxvk/dxvk_graphics.cpp \
	src/dxvk/dxvk_hang.cpp \
	src/dxvk/dxvk_image.cpp \
	src/dxvk/dxvk_implicit_resolve.cpp \
	src/dxvk/dxvk_instance.cpp \
	src/dxvk/dxvk_memory.cpp \
	src/dxvk/dxvk_meta_blit.cpp \
	src/dxvk/dxvk_meta_clear.cpp \
	src/dxvk/dxvk_meta_copy.cpp \
	src/dxvk/dxvk_meta_mipgen.cpp \
	src/dxvk/dxvk_meta_resolve.cpp \
	src/dxvk/dxvk_options.cpp \
	src/dxvk/dxvk_pipelayout.cpp \
	src/dxvk/dxvk_pipemanager.cpp \
	src/dxvk/dxvk_presenter.cpp \
	src/dxvk/dxvk_queue.cpp \
	src/dxvk/dxvk_sampler.cpp \
	src/dxvk/dxvk_shader.cpp \
	src/dxvk/dxvk_shader_builtin.cpp \
	src/dxvk/dxvk_shader_cache.cpp \
	src/dxvk/dxvk_shader_io.cpp \
	src/dxvk/dxvk_shader_ir.cpp \
	src/dxvk/dxvk_shader_key.cpp \
	src/dxvk/dxvk_shader_spirv.cpp \
	src/dxvk/dxvk_signal.cpp \
	src/dxvk/dxvk_sparse.cpp \
	src/dxvk/dxvk_staging.cpp \
	src/dxvk/dxvk_stats.cpp \
	src/dxvk/dxvk_swapchain_blitter.cpp \
	src/dxvk/dxvk_unbound.cpp \
	src/dxvk/dxvk_util.cpp \
	src/dxvk/dxvk_umd_exts.cpp \
	src/dxvk/hud/dxvk_hud.cpp \
	src/dxvk/hud/dxvk_hud_font.cpp \
	src/dxvk/hud/dxvk_hud_item.cpp \
	src/dxvk/hud/dxvk_hud_renderer.cpp

D3D10_SRC := \
	src/d3d10/d3d10_blend.cpp \
	src/d3d10/d3d10_buffer.cpp \
	src/d3d10/d3d10_depth_stencil.cpp \
	src/d3d10/d3d10_device.cpp \
	src/d3d10/d3d10_input_layout.cpp \
	src/d3d10/d3d10_multithread.cpp \
	src/d3d10/d3d10_query.cpp \
	src/d3d10/d3d10_rasterizer.cpp \
	src/d3d10/d3d10_sampler.cpp \
	src/d3d10/d3d10_texture.cpp \
	src/d3d10/d3d10_util.cpp \
	src/d3d10/d3d10_view_dsv.cpp \
	src/d3d10/d3d10_view_rtv.cpp \
	src/d3d10/d3d10_view_srv.cpp

D3D11_SRC := \
	src/d3d11/d3d11_annotation.cpp \
	src/d3d11/d3d11_blend.cpp \
	src/d3d11/d3d11_buffer.cpp \
	src/d3d11/d3d11_class_linkage.cpp \
	src/d3d11/d3d11_cmdlist.cpp \
	src/d3d11/d3d11_context.cpp \
	src/d3d11/d3d11_context_def.cpp \
	src/d3d11/d3d11_context_ext.cpp \
	src/d3d11/d3d11_context_imm.cpp \
	src/d3d11/d3d11_cuda.cpp \
	src/d3d11/d3d11_depth_stencil.cpp \
	src/d3d11/d3d11_device.cpp \
	src/d3d11/d3d11_enums.cpp \
	src/d3d11/d3d11_features.cpp \
	src/d3d11/d3d11_fence.cpp \
	src/d3d11/d3d11_gdi.cpp \
	src/d3d11/d3d11_initializer.cpp \
	src/d3d11/d3d11_input_layout.cpp \
	src/d3d11/d3d11_interop.cpp \
	src/d3d11/d3d11_main.cpp \
	src/d3d11/d3d11_on_12.cpp \
	src/d3d11/d3d11_options.cpp \
	src/d3d11/d3d11_query.cpp \
	src/d3d11/d3d11_rasterizer.cpp \
	src/d3d11/d3d11_resource.cpp \
	src/d3d11/d3d11_sampler.cpp \
	src/d3d11/d3d11_shader.cpp \
	src/d3d11/d3d11_state.cpp \
	src/d3d11/d3d11_state_object.cpp \
	src/d3d11/d3d11_swapchain.cpp \
	src/d3d11/d3d11_texture.cpp \
	src/d3d11/d3d11_util.cpp \
	src/d3d11/d3d11_video.cpp \
	src/d3d11/d3d11_view_dsv.cpp \
	src/d3d11/d3d11_view_rtv.cpp \
	src/d3d11/d3d11_view_srv.cpp \
	src/d3d11/d3d11_view_uav.cpp

DXGI_SRC := \
	src/dxgi/dxgi_adapter.cpp \
	src/dxgi/dxgi_enums.cpp \
	src/dxgi/dxgi_factory.cpp \
	src/dxgi/dxgi_format.cpp \
	src/dxgi/dxgi_monitor.cpp \
	src/dxgi/dxgi_options.cpp

DXVK_SHADERS := \
	src/dxvk/shaders/dxvk_cursor_vert.vert \
	src/dxvk/shaders/dxvk_cursor_frag.frag \
	src/dxvk/shaders/dxvk_dummy_frag.frag \
	src/dxvk/shaders/dxvk_mipgen.comp \
	src/dxvk/shaders/dxvk_present_frag.frag \
	src/dxvk/shaders/dxvk_present_frag_blit.frag \
	src/dxvk/shaders/dxvk_present_frag_ms.frag \
	src/dxvk/shaders/dxvk_present_frag_ms_blit.frag \
	src/dxvk/shaders/dxvk_present_vert.vert \
	src/dxvk/hud/shaders/hud_chunk_frag_background.frag \
	src/dxvk/hud/shaders/hud_chunk_frag_visualize.frag \
	src/dxvk/hud/shaders/hud_chunk_vert_background.vert \
	src/dxvk/hud/shaders/hud_chunk_vert_visualize.vert \
	src/dxvk/hud/shaders/hud_frame_time_eval.comp \
	src/dxvk/hud/shaders/hud_graph_frag.frag \
	src/dxvk/hud/shaders/hud_graph_vert.vert \
	src/dxvk/hud/shaders/hud_text_frag.frag \
	src/dxvk/hud/shaders/hud_text_vert.vert

D3D11_SHADERS := \
	src/d3d11/shaders/d3d11_video_blit_frag.frag \
	src/d3d11/shaders/d3d11_video_blit_vert.vert \
	src/d3d11/shaders/d3d11_composition_frag.frag \
	src/d3d11/shaders/d3d11_composition_vert.vert

TRITON_SRC := \
	tritonDDI.c \
	tritonDxbc.c \
	tritonQuery.c \
	tritonResource.c \
	tritonShader.c \
	tritonState.c \
	tritonView.c

UMD_C_OBJS   := $(addprefix $(BUILD_DIR)/,a740_adapter.o a740_device.o a740_resource.o a740_dxgi.o a740_vk_bootstrap.o)
UMD_CXX_OBJS := $(addprefix $(BUILD_DIR)/,a740_dxvk.o a740_d11_video.o)
TRITON_OBJS  := $(addprefix $(BUILD_DIR)/triton/,$(addsuffix .o,$(basename $(TRITON_SRC))))

DXVK_SHADER_HEADERS := $(addprefix $(BUILD_DIR)/,$(addsuffix .h,$(basename $(DXVK_SHADERS) $(D3D11_SHADERS))))
DXGI_OBJS           := $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(basename $(DXGI_SRC))))
DXVK_OBJS           := $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(basename $(UTIL_SRC) $(DXBC_SRC) $(DXVK_SRC) $(VK_COMMON_SRC) $(SPIRV_SRC))))
D3D11_OBJS          := $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(basename $(D3D11_SRC) $(D3D10_SRC))))

.DEFAULT_GOAL := $(BUILD_DIR)/dist/$(UMD_NAME).dll

$(BUILD_DIR)/dist/$(UMD_NAME).dll: $(BUILD_DIR)/$(UMD_NAME).dll | $(BUILD_DIR)/dist
	cp $< $@
	$(STRIP) --strip-debug $@

$(BUILD_DIR)/$(UMD_NAME).dll: $(DXVK_SHADER_HEADERS) $(UMD_C_OBJS) $(UMD_CXX_OBJS) $(BUILD_DIR)/a740_d3d11umd.res $(BUILD_DIR)/triton.a $(BUILD_DIR)/dxvk-d3d11.a $(BUILD_DIR)/dxvk-dxgi.a $(BUILD_DIR)/dxvk.a $(DEF_FILE) | $(BUILD_DIR)
	$(CXX) -o $@ $(UMD_C_OBJS) $(UMD_CXX_OBJS) $(BUILD_DIR)/a740_d3d11umd.res $(BUILD_DIR)/triton.a $(BUILD_DIR)/dxvk-d3d11.a $(BUILD_DIR)/dxvk-dxgi.a $(BUILD_DIR)/dxvk.a $(DEF_FILE) $(LDFLAGS)

$(BUILD_DIR)/a740_d3d11umd.res: a740_d3d11umd.rc | $(BUILD_DIR)
	$(WINDRES) -O res -o $@ $<

$(BUILD_DIR)/triton.a: $(TRITON_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/dxvk.a: $(DXVK_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/dxvk-d3d11.a: $(D3D11_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/dxvk-dxgi.a: $(DXGI_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/%.o: %.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD_DIR)/%.o: %.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD_DIR)/triton/%.o: thirdparty/triton/%.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD_DIR)/%.o: $(DXVK_PATH)/%.cpp $(DXVK_SHADER_HEADERS) $(BUILD_DIR)/version.h $(BUILD_DIR)/buildenv.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD_DIR)/%.o: $(DXVK_PATH)/%.c $(DXVK_SHADER_HEADERS) $(BUILD_DIR)/version.h $(BUILD_DIR)/buildenv.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD_DIR)/%.h: $(DXVK_PATH)/%.comp | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GLSLANG) $(GLSL_ARGS) -V --vn "$(basename $(notdir $<))" $< -o $@

$(BUILD_DIR)/%.h: $(DXVK_PATH)/%.vert | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GLSLANG) $(GLSL_ARGS) -V --vn "$(basename $(notdir $<))" $< -o $@

$(BUILD_DIR)/%.h: $(DXVK_PATH)/%.frag | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GLSLANG) $(GLSL_ARGS) -V --vn "$(basename $(notdir $<))" $< -o $@

DXVK_VERSION_DEPS := $(DXVK_PATH)/version.h.in thirdparty/gen_dxvk_version.py \
	$(addprefix $(DXVK_PATH)/,$(UTIL_SRC) $(DXBC_SRC) $(DXVK_SRC) $(VK_COMMON_SRC) $(SPIRV_SRC) $(D3D11_SRC) $(D3D10_SRC) $(DXGI_SRC) $(DXVK_SHADERS) $(D3D11_SHADERS))

$(BUILD_DIR)/version.h: $(DXVK_VERSION_DEPS) | $(BUILD_DIR)
	$(PYTHON) thirdparty/gen_dxvk_version.py --root $(DXVK_PATH) --output $@ --target "$(DXVK_TARGET)" --compiler "$(DXVK_COMPILER_VERSION)" --flags "$(CXXFLAGS) $(GLSL_ARGS)"

$(BUILD_DIR)/buildenv.h: $(DXVK_PATH)/buildenv.h.in | $(BUILD_DIR)
	sed "s#@BUILD_TARGET@#$(DXVK_TARGET)#; s#@BUILD_COMPILER@#$(DXVK_COMPILER)#; s#@BUILD_COMPILER_VERSION@#$(DXVK_COMPILER_VERSION)#;" $< > $@

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/dist: | $(BUILD_DIR)
	mkdir -p $@

.PHONY: clean
clean:
	rm -rf $(BUILD_DIR)
