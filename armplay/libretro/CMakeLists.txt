# ArmPlay: Xenia as a libretro core. Included at the end of Xeo's app/src/main/cpp/CMakeLists.txt (see apply_patch.py), so all
# of Xeo's source lists and settings are here. The same sources as Xeo's libxeo.so, without its app, its Java bridge and its
# Android window code (this core brings its own window, sound and controllers).
set(ARMPLAY_UI_SRCS ${XE_UI_SRCS})
list(FILTER ARMPLAY_UI_SRCS EXCLUDE REGEX "window_android\\.cc$|windowed_app_context_android\\.cc$|windowed_app_main_android\\.cc$|file_picker_android\\.cc$")

add_library(xenia_libretro SHARED
  ${CMAKE_CURRENT_LIST_DIR}/xenia_libretro.cc
  ${XE_BASE_SRCS}
  ${XE_BASE_PLATFORM_SRCS}
  ${XE_CORE_SRCS}
  ${XE_CPU_SRCS}
  ${XE_GPU_SRCS}
  ${XE_GPU_VULKAN_SRCS}
  ${XE_GPU_NULL_SRCS}
  ${XE_APU_SRCS}
  ${XE_APU_NOP_SRCS}
  ${XE_HID_SRCS}
  ${XE_HID_NOP_SRCS}
  ${XE_KERNEL_SRCS}
  ${XE_PATCHER_SRCS}
  ${XE_VFS_SRCS}
  ${ARMPLAY_UI_SRCS}
  ${XE_UI_VULKAN_SRCS}
  ${XE_SNAPPY_SRCS}
  ${XE_AES_SRCS}
  ${XE_MSPACK_SRCS}
  ${XE_DXBC_SRCS}
  ${XE_XXHASH_SRCS}
  ${XE_IMGUI_SRCS}
  ${XE_CAPSTONE_SRCS}
  ${XE_GLSLANG_SPIRV_SRCS}
  ${XE_ZARCHIVE_SRCS}
  ${XE_XBYAK_AARCH64_SRCS}
  ${CMAKE_CURRENT_SOURCE_DIR}/discord_stubs.c
  ${CMAKE_CURRENT_SOURCE_DIR}/ffmpeg_stubs.c
  ${CMAKE_CURRENT_SOURCE_DIR}/debug_window_stubs.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/stb_impl.cc
)
foreach(prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS)
  get_target_property(v xeo ${prop})
  if(v)
    set_property(TARGET xenia_libretro PROPERTY ${prop} "${v}")
  endif()
endforeach()
get_target_property(xeo_deps xeo MANUALLY_ADDED_DEPENDENCIES)
if(xeo_deps)
  add_dependencies(xenia_libretro ${xeo_deps})
endif()
target_include_directories(xenia_libretro PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_compile_definitions(xenia_libretro PRIVATE ARMPLAY_LIBRETRO)
target_link_libraries(xenia_libretro ${LIB_LOG} ${LIB_ANDROID} ${LIB_VULKAN} ${LIB_EGL} ${LIB_DL} ${LIB_M} z mediandk nativewindow GLESv3)
set_target_properties(xenia_libretro PROPERTIES OUTPUT_NAME "xenia_libretro_android")
target_link_options(xenia_libretro PRIVATE "-Wl,--exclude-libs,ALL" "-Wl,-Bsymbolic")
