cmake_minimum_required(VERSION 3.20)
project(ps2-web-recomp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PS2_GENERATED "" CACHE PATH "Folder with the C++ generated for a game")
option(PS2_WGPU "Use the WebGPU renderer when wgpu-native is present" ON)
option(PS2_WINDOW "Build the SDL2 window frontend when SDL2 is found" ON)
option(PS2_HOT_NATIVES "Link the converted hot game functions (runtime/src/hot_natives.cpp); 32-bit only, needs their addresses in natives.txt" OFF)

if(EMSCRIPTEN)
    add_compile_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
    add_link_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
endif()

if(NOT EMSCRIPTEN)
    add_executable(eerecomp
        recomp/main.cpp
        recomp/r5900.cpp
        recomp/elf.cpp
        recomp/analysis.cpp
        recomp/codegen.cpp
        recomp/snr2.cpp)
    target_compile_options(eerecomp PRIVATE -Wall -Wextra)

    add_executable(vujit_dump recomp/vujit_dump.cpp runtime/src/vu_jit.cpp)
    target_include_directories(vujit_dump PRIVATE runtime/include runtime/src)
    add_executable(vurecomp recomp/vurecomp.cpp)
    target_include_directories(vurecomp PRIVATE runtime/include)
    target_compile_options(vurecomp PRIVATE -Wall -Wextra)
endif()

add_library(ps2runtime STATIC
    runtime/src/memory.cpp
    runtime/src/dispatch.cpp
    runtime/src/system.cpp
    runtime/src/kernel.cpp
    runtime/src/hw.cpp
    runtime/src/cop.cpp
    runtime/src/disc.cpp
    runtime/src/dmac.cpp
    runtime/src/vif.cpp
    runtime/src/framecap.cpp
    runtime/src/vu_micro.cpp
    runtime/src/vu_jit.cpp
    runtime/src/vu_jit_web.cpp
    runtime/src/natives.cpp
    runtime/src/ipu/ipu.cpp
    runtime/src/gs/gs.cpp
    runtime/src/gs/gif.cpp
    runtime/src/gs/queue.cpp
    runtime/src/render/render.cpp
    runtime/src/render/model.cpp
    runtime/src/gs/raster.cpp
    runtime/src/iop/cpu.cpp
    runtime/src/iop/kernel.cpp
    runtime/src/iop/libs.cpp
    runtime/src/iop/hw.cpp
    runtime/src/iop/spu2.cpp
    runtime/src/iop/sio2.cpp
    runtime/src/iop/io.cpp
    runtime/src/iop/cdvd.cpp
    runtime/src/iop/sif.cpp
    runtime/src/iop/cdvdfsv.cpp
    $<IF:$<BOOL:${VITA}>,runtime/src/platform/vita.cpp,runtime/src/platform/posix.cpp>)
target_include_directories(ps2runtime PUBLIC runtime/include)
if(NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    target_link_libraries(ps2runtime PUBLIC Threads::Threads)
endif()
target_compile_options(ps2runtime PRIVATE -Wall -Wextra)
if(VITA)
    # tools/build.sh turns off instruction scheduling and GCSE for the generated units (half
    # of GCC's time there, D7); the runtime's own loops (IPU, GS renderer, VU) get them back.
    target_compile_options(ps2runtime PRIVATE -fschedule-insns -fgcse)
    # The Vita release flags are -O2 (tools/build.sh, for the huge generated units). The hot runtime files
    # (GS renderer, GIF/VIF/VU1, queues) get -O3: PaRappa 2 lessons, section 5. Not bit-exactness related.
    option(PS2_RUNTIME_O3 "Compile the hot runtime files at -O3 on the Vita" ON)
    if(PS2_RUNTIME_O3)
        set_source_files_properties(runtime/src/gs/hw/hw.cpp runtime/src/gs/hw/gl_thread.cpp runtime/src/gs/gs.cpp runtime/src/gs/gif.cpp runtime/src/gs/queue.cpp
            runtime/src/vif.cpp runtime/src/vu_micro.cpp runtime/src/dmac.cpp PROPERTIES COMPILE_OPTIONS "-O3")
    endif()
endif()

# Hardware GS renderer (PS2_GS=hw, GT4Vita D8): GLES2 through Mesa EGL on Linux, vitaGL on
# the Vita. The Vita needs vitaGL built with STORE_DEPTH_STENCIL=1 (tools/build_vitagl.sh):
# the SDK's build drops a framebuffer's depth whenever drawing moves to another target.
if(VITA)
    set(PS2_VITAGL_LIB "${CMAKE_SOURCE_DIR}/../upstream/vitaGL/libvitaGL.a" CACHE FILEPATH "vitaGL from tools/build_vitagl.sh")
    if(EXISTS "${PS2_VITAGL_LIB}")
        target_sources(ps2runtime PRIVATE runtime/src/gs/hw/hw.cpp runtime/src/gs/hw/gl_thread.cpp)
        target_compile_definitions(ps2runtime PRIVATE PS2_HW)
        target_link_libraries(ps2runtime PUBLIC "${PS2_VITAGL_LIB}" vitashark SceShaccCgExt mathneon taihen_stub kubridge_stub_weak SceShaccCg_stub
            SceKernelDmacMgr_stub SceGxm_stub SceDisplay_stub SceAppMgr_stub SceCommonDialog_stub SceIme_stub SceSysmodule_stub)
        set(PS2_HW_VITA ON)
    else()
        message(WARNING "no ${PS2_VITAGL_LIB}: building without PS2_GS=hw (run tools/build_vitagl.sh)")
    endif()
elseif(NOT EMSCRIPTEN)
    find_path(PS2_GLES2_INCLUDE GLES2/gl2.h)
    find_library(PS2_GLES2_LIB GLESv2)
    find_library(PS2_EGL_LIB EGL)
    if(PS2_GLES2_INCLUDE AND PS2_GLES2_LIB AND PS2_EGL_LIB)
        target_sources(ps2runtime PRIVATE runtime/src/gs/hw/hw.cpp runtime/src/gs/hw/gl_thread.cpp)
        target_compile_definitions(ps2runtime PRIVATE PS2_HW)
        target_link_libraries(ps2runtime PUBLIC ${PS2_GLES2_LIB} ${PS2_EGL_LIB})
    endif()
endif()

set(PS2_WGPU_DIR "${CMAKE_SOURCE_DIR}/third_party/wgpu-native" CACHE PATH "wgpu-native release folder")
if(PS2_WGPU AND (EMSCRIPTEN OR EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a"))
    set(PS2_GS_WGSL "${CMAKE_BINARY_DIR}/gs_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_GS_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/gs.wgsl -DOUT=${PS2_GS_WGSL} -DNAME=kGsShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/gs.wgsl cmake/embed.cmake)
    set(PS2_BLIT_WGSL "${CMAKE_BINARY_DIR}/blit_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_BLIT_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/blit.wgsl -DOUT=${PS2_BLIT_WGSL} -DNAME=kBlitShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/blit.wgsl cmake/embed.cmake)
    target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu.cpp "${PS2_GS_WGSL}" "${PS2_BLIT_WGSL}")
    target_compile_definitions(ps2runtime PUBLIC PS2_GPU)
    if(EMSCRIPTEN)
        target_compile_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
        target_link_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
    else()
        target_include_directories(ps2runtime PRIVATE "${PS2_WGPU_DIR}/include")
        target_link_libraries(ps2runtime PUBLIC "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
        if(APPLE)
            target_link_libraries(ps2runtime PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
        endif()
    endif()
endif()

if(PS2_GENERATED)
    file(GLOB PS2_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/*.cpp")
    add_library(ps2game STATIC ${PS2_UNITS})
    target_include_directories(ps2game PRIVATE "${PS2_GENERATED}")
    target_link_libraries(ps2game PUBLIC ps2runtime)
    target_compile_options(ps2game PRIVATE -Wno-unused-label -Wno-unused-variable)
    # The VU1 programs are small next to the EE units and are NEON maths on an in-order CPU:
    # they get the scheduling and GCSE that the global flags turn off for the big EE units.
    file(GLOB PS2_VU_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/vu1_*.cpp")
    set_source_files_properties(${PS2_VU_UNITS} PROPERTIES COMPILE_OPTIONS "-fschedule-insns;-fgcse")

    if(EMSCRIPTEN)
        set(PS2_WEB_ELF "" CACHE FILEPATH "Game executable preloaded as /game/core.elf")
        set(PS2_WEB_BOOT_FILE "" CACHE FILEPATH "Text file holding the argv[0] the game sees, preloaded as /game/boot.txt")
        set(PS2_WEB_PATCHES "" CACHE FILEPATH "Patch list the runtime writes into memory, preloaded as /game/patches.txt")
        add_executable(ps2web host/web.cpp)
        if(PS2_WEB_BOOT_FILE)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_BOOT_FILE}@/game/boot.txt\"")
        endif()
        if(PS2_WEB_PATCHES)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_PATCHES}@/game/patches.txt\"")
        endif()
        target_link_libraries(ps2web PRIVATE ps2game ps2runtime)
        target_link_options(ps2web PRIVATE --profiling-funcs -sJSPI -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=268435456 -sPTHREAD_POOL_SIZE=2 -sALLOW_TABLE_GROWTH=1 -lidbfs.js -sSTACK_SIZE=16777216 -sENVIRONMENT=web
            -sEXPORTED_FUNCTIONS=_main,_ps2web_pad,_ps2web_pad_connected,_ps2web_resize,_ps2web_gpu_ms,_ps2web_frames,_ps2web_primitives,_ps2web_audio_ring,_ps2web_audio_queued_ms,_ps2web_idle_ms,_ps2web_vu_interpreted,_ps2web_quick_state,_ps2web_video_options,_ps2web_stream
            -sEXPORTED_RUNTIME_METHODS=callMain,addRunDependency,removeRunDependency,HEAPU8,ENV
            --shell-file ${CMAKE_SOURCE_DIR}/web/shell.html --preload-file ${PS2_WEB_ELF}@/game/core.elf)
        set_target_properties(ps2web PROPERTIES SUFFIX ".html" LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/shell.html)
        return()
    endif()

    add_executable(ps2run host/main.cpp host/gt4_core.cpp)
    find_package(ZLIB REQUIRED)
    target_link_libraries(ps2run PRIVATE ps2game ps2runtime ZLIB::ZLIB)
    # Hand-written VU1 programs of the game (PS2_VU_NATIVE=1 turns them on); linked into the executable
    # itself so that its strong register_native_programs() replaces the weak one of the runtime
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/games/gt4/vu1_natives.cpp")
        target_sources(ps2run PRIVATE games/gt4/vu1_natives.cpp)
        set_source_files_properties(games/gt4/vu1_natives.cpp PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/runtime/src;${CMAKE_CURRENT_SOURCE_DIR}/games/gt4")
    endif()
    if(PS2_HOT_NATIVES)
        target_sources(ps2run PRIVATE runtime/src/hot_natives.cpp)
        set_source_files_properties(runtime/src/hot_natives.cpp PROPERTIES COMPILE_FLAGS "-I${CMAKE_SOURCE_DIR}/../native/arm-compile/shim -Wno-unused-parameter")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_sources(ps2run PRIVATE host/profile.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
    endif()
    if(PS2_WINDOW)
        find_package(SDL2 QUIET)
    endif()
    if(PS2_WINDOW AND SDL2_FOUND AND NOT EMSCRIPTEN)
        target_sources(ps2run PRIVATE host/window.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
        target_link_libraries(ps2run PRIVATE SDL2::SDL2)
    endif()
    if(VITA)
        # The Vita app: the SDL2 frontend plus host/vita.cpp (log, options file, paths under
        # ux0:data/gt4vita), packed as a VPK. ATTRIBUTE2=12 asks for the extended memory budget.
        target_sources(ps2run PRIVATE host/vita.cpp host/stability.cpp)
        target_compile_options(ps2run PRIVATE -fschedule-insns -fgcse)  # as ps2runtime
        # libgcc and libstdc++ reach pthread through weak references, which a static link leaves
        # at 0 unless something else pulls those functions in. They decide whether threads
        # exist by pthread_cancel: without it thread_local is one copy shared by all threads
        # and std::mutex locks nothing, which corrupted the heap in threaded mode (00.05,
        # test 5). std::condition_variable and call_once would call the others at address 0.
        foreach(symbol pthread_cancel pthread_once pthread_cond_wait pthread_cond_timedwait pthread_cond_signal
                       pthread_cond_broadcast pthread_cond_destroy)
            target_link_options(ps2run PRIVATE "LINKER:--undefined=${symbol}")
        endforeach()
        # vita-elf-create puts its export tables (about 4 KB) after the code: with 4 KB pages
        # the gap before the data segment can be smaller than that (test 49, 3180 bytes).
        target_link_options(ps2run PRIVATE "LINKER:-z,max-page-size=0x10000" "LINKER:-z,common-page-size=0x10000")
        if(PS2_HW_VITA)
            target_compile_definitions(ps2run PRIVATE PS2_HW)
        endif()
        include("${VITASDK}/share/vita.cmake" REQUIRED)
        set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")
        vita_create_self(eboot.bin ps2run)
        # The owner's own bubble art (games/gt4/livearea, gitignored, personal use only) when
        # present, else the placeholders in host/vita/sce_sys.
        set(PS2_ART "${CMAKE_CURRENT_SOURCE_DIR}/games/gt4/livearea")
        if(EXISTS "${PS2_ART}/icon0.png" AND EXISTS "${PS2_ART}/bg.png" AND EXISTS "${PS2_ART}/startup.png")
            set(PS2_ICON "${PS2_ART}/icon0.png")
            set(PS2_BG "${PS2_ART}/bg.png")
            set(PS2_STARTUP "${PS2_ART}/startup.png")
        else()
            set(PS2_ICON host/vita/sce_sys/icon0.png)
            set(PS2_BG host/vita/sce_sys/livearea/contents/bg.png)
            set(PS2_STARTUP host/vita/sce_sys/livearea/contents/startup.png)
        endif()
        vita_create_vpk(GT4Vita.vpk GT4V00001 eboot.bin VERSION 00.05 NAME "Gran Turismo 4"
            FILE ${PS2_ICON} sce_sys/icon0.png
                 ${PS2_BG} sce_sys/livearea/contents/bg.png
                 ${PS2_STARTUP} sce_sys/livearea/contents/startup.png
                 host/vita/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml)
    endif()
endif()
