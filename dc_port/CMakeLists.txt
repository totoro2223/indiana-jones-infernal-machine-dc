# Port de Dreamcast. Se compila con tools/build.ps1 (toolchain de KallistiOS).
cmake_minimum_required(VERSION 3.20)
project(ijim_dc C ASM)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(PORTS $ENV{KOS_BASE}/../kos-ports)
set(GAME ${REPO}/decomp/src/matching)
set(PC ${REPO}/pc_port)

# --- Juego: los TU originales; el hardware (libultra/io) lo sustituye src/dc_hw.c ---
file(GLOB_RECURSE game_src CONFIGURE_DEPENDS ${GAME}/*.c)
list(FILTER game_src EXCLUDE REGEX "/libultra/(libc|gu|io)/|/libultra/os/(gettime|settime|settimer|timerintr|initialize|virtualtophysical|(re)?setglobalintmask)\\.c$|/main/io/heap\\.c$")
# El mezclador de MusyX y las voces GSM los sustituye src/dc_snd.c.
list(FILTER game_src EXCLUDE REGEX "/musyx/runtime/(hardware_(cache|dsp|studio)|stream|stream_core)\\.c$|/main/io/stream_dma\\.c$|/overlay/audio(/.*|_stream_slot_cell_ptr_get)\\.c$")
# Parches sobre una copia: ganchos del guardado rapido (01 del pc_port) y los de patches/.
file(GLOB dc_patches CONFIGURE_DEPENDS patches/*.patch)
file(REMOVE_RECURSE ${CMAKE_BINARY_DIR}/patches)
file(COPY ${PC}/patches/decomp/01_savestates.patch ${dc_patches} DESTINATION ${CMAKE_BINARY_DIR}/patches)
execute_process(COMMAND ${Python3_EXECUTABLE} ${PC}/tools/apply_decomp_patches.py
  --src-dir ${GAME} --patch-dir ${CMAKE_BINARY_DIR}/patches --out-dir ${CMAKE_BINARY_DIR}/patched
  --manifest ${CMAKE_BINARY_DIR}/patched.txt COMMAND_ERROR_IS_FATAL ANY)
file(STRINGS ${CMAKE_BINARY_DIR}/patched.txt patched)
foreach(rel ${patched})
  list(REMOVE_ITEM game_src ${GAME}/${rel})
  list(APPEND game_src ${CMAKE_BINARY_DIR}/patched/${rel})
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GAME}/${rel})
endforeach()
list(APPEND game_src ${PC}/src/hle/pc_worldsnap.c
  ${PC}/src/matched_compat/main/io/heap.c)
add_library(game OBJECT ${game_src})
target_include_directories(game PRIVATE include ${REPO}/decomp/include ${REPO}/decomp ${PC}/include)
target_compile_definitions(game PRIVATE PC_PORT=1)
target_compile_options(game PRIVATE -std=gnu89 -O2 -w
  -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -fno-aggressive-loop-optimizations
  -fno-math-errno -include ${CMAKE_CURRENT_SOURCE_DIR}/include/dc_prefix.h)
set_source_files_properties(${PC}/src/hle/pc_worldsnap.c PROPERTIES COMPILE_OPTIONS -std=gnu99)
# diverge con -O2, ver pc_port/CMakeLists.txt
set_source_files_properties(${GAME}/musyx/runtime/snd_midictrl.c PROPERTIES COMPILE_OPTIONS -O0)

# --- Capa de Dreamcast y rutinas ASM del original ya escritas en C en el pc_port ----
add_library(base OBJECT
  src/main.c src/dc_os.c src/dc_hw.c src/dc_data.c src/dc_snd.c src/dc_save.c src/dc_ui.c src/dc_selftest.c src/dc_asmtest.c src/dc_switch.S src/dc_math.S src/dc_geom.S src/dc_naboo.c src/dc_shadow.c src/dc_bump.c src/dc_tex.c
  ${PC}/src/hle/pc_hle_asm_rewrites.c ${PC}/src/hle/pc_hle_closure_stubs.c
  ${PC}/src/hle/pc_hle_cog_vm.c ${PC}/src/hle/pc_cache_range.c ${PC}/src/hle/pc_libm_alias.c)
target_include_directories(base PRIVATE include ${PC}/include ${PORTS}/include)
# el dibujo: sin NaN ni ceros con signo que cuidar
set_source_files_properties(src/dc_naboo.c src/dc_shadow.c src/dc_bump.c PROPERTIES COMPILE_OPTIONS "-O3;-ffinite-math-only;-fno-signed-zeros;-fno-trapping-math;-fassociative-math;-freciprocal-math")
target_compile_options(base PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2 -fno-strict-aliasing -fwrapv -fno-math-errno>)

option(DC_GFX_TEST "Arranca la prueba del render (src/dc_gfxtest.c)" OFF)
if(DC_GFX_TEST)
  target_sources(base PRIVATE src/dc_gfxtest.c)
  target_compile_definitions(base PRIVATE DC_GFX_TEST)
endif()
# 4 MB como la N64 sin Expansion Pak, aunque la arena este en otra direccion (dc_hw.c).
set_source_files_properties(${PC}/src/matched_compat/main/io/heap.c PROPERTIES COMPILE_DEFINITIONS
  "get_dslot_dev_base_offset=ref_get_dslot_dev_base_offset;assert_fail_format_copy_and_halt=ref_assert_fail_format_copy_and_halt")
# Lo que ya esta en ASM (dc_math.S): la version en C queda como ref_* para dc_asmtest.c.
set_source_files_properties(${PC}/src/hle/pc_hle_asm_rewrites.c PROPERTIES COMPILE_DEFINITIONS
  "rsp_matrix_pack=ref_rsp_matrix_pack;math_scalar_util_3=ref_math_scalar_util_3;math_scalar_util_4=ref_math_scalar_util_4;math_scalar_util_5=ref_math_scalar_util_5;rle_zero_fill_writer=ref_rle_zero_fill_writer")
set_source_files_properties(${GAME}/main/math/math_lib.c PROPERTIES COMPILE_DEFINITIONS
  "vec3_normalize=ref_vec3_normalize;math_scalar_util_2=ref_math_scalar_util_2")

option(DC_SND_TEST "Autoprueba del sonido (src/dc_sndtest.c) en vez del juego" OFF)
if(DC_SND_TEST)
  target_sources(base PRIVATE src/dc_sndtest.c)
  target_compile_definitions(base PRIVATE DC_SND_TEST=1)
  set_source_files_properties(src/dc_snd.c PROPERTIES COMPILE_DEFINITIONS heap_alloc=dc_sndtest_alloc) # sin el heap del juego
endif()

option(DC_SND_LOG "El sonido cuenta por el puerto serie que tiene en marcha" OFF)
if(DC_SND_LOG)
  target_compile_definitions(base PRIVATE DC_SND_LOG=1)
endif()

# --- Datos del juego y alias de nombres -------------------------------------------
# Los punteros a funcion de los datos necesitan saber que funciones existen: van despues de compilar.
set(IJIM_ROM ${REPO}/../rom/ijim_usa.z64 CACHE FILEPATH "ROM USA .z64 del usuario; vacio = datos a cero")
set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_gamedata.py)
file(GENERATE OUTPUT objects.txt CONTENT "\"$<JOIN:$<TARGET_OBJECTS:game>,\"\n\">\"\n\"$<JOIN:$<TARGET_OBJECTS:base>,\"\n\">\"\n") # comillas: rutas con espacios
add_custom_command(OUTPUT gamedata.S aliases.ld
  COMMAND ${Python3_EXECUTABLE} ${GEN} ${PC} objects.txt ${CMAKE_NM} gamedata.S aliases.ld ${IJIM_ROM}
  DEPENDS ${GEN} ${PC}/src/data_symbols.S ${PC}/src/fn_aliases.ld ${IJIM_ROM}
    $<TARGET_OBJECTS:game> $<TARGET_OBJECTS:base> VERBATIM)

add_executable(ijim_dc.elf ${CMAKE_CURRENT_BINARY_DIR}/gamedata.S $<TARGET_OBJECTS:game> $<TARGET_OBJECTS:base>)
# Sin --gc-sections: a muchas funciones solo se llega por tablas de datos de la ROM.
target_link_options(ijim_dc.elf PRIVATE -Wl,--no-gc-sections -Wl,-Map=ijim_dc.map ${CMAKE_CURRENT_BINARY_DIR}/aliases.ld)
set_target_properties(ijim_dc.elf PROPERTIES LINKER_LANGUAGE C LINK_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/aliases.ld)
# La zlib de KOS convive con la del juego: se le antepone dcz_ a todos sus simbolos.
execute_process(COMMAND ${CMAKE_NM} -g --defined-only ${PORTS}/lib/libz.a
  OUTPUT_VARIABLE syms ERROR_QUIET COMMAND_ERROR_IS_FATAL ANY)
string(REGEX MATCHALL "[0-9a-f]+ [A-Z] _[A-Za-z0-9_]+" syms "${syms}")
list(TRANSFORM syms REPLACE "^[0-9a-f]+ [A-Z] _(.+)$" "_\\1 _dcz_\\1")
list(REMOVE_DUPLICATES syms)
list(JOIN syms "\n" syms)
file(WRITE ${CMAKE_BINARY_DIR}/zsyms.txt "${syms}\n")
execute_process(COMMAND ${CMAKE_OBJCOPY} --redefine-syms=${CMAKE_BINARY_DIR}/zsyms.txt
  ${PORTS}/lib/libz.a ${CMAKE_BINARY_DIR}/libdcz.a COMMAND_ERROR_IS_FATAL ANY)
target_link_libraries(ijim_dc.elf PRIVATE ${CMAKE_BINARY_DIR}/libdcz.a pthread)

option(IJIM_SELFTEST "Autopruebas de VMU, ASM y planificador en vez del juego" OFF)
if(IJIM_SELFTEST)
  target_compile_definitions(base PRIVATE IJIM_SELFTEST=1)
endif()
option(IJIM_STRICT "MMU encendida: un puntero nulo falla en vez de leer la BIOS" OFF)
if(IJIM_STRICT)
  target_compile_definitions(base PRIVATE IJIM_STRICT=1)
endif()
set(IJIM_LEVEL "" CACHE STRING "Entra directo a ese nivel (0-16), para pruebas")
if(NOT IJIM_LEVEL STREQUAL "")
  set_property(SOURCE src/main.c APPEND PROPERTY COMPILE_DEFINITIONS IJIM_LEVEL=${IJIM_LEVEL})
endif()
set(IJIM_SCRIPT "" CACHE FILEPATH "Guion de mando y capturas (src/dc_script.c), para pruebas")
if(NOT IJIM_SCRIPT STREQUAL "")
  target_sources(base PRIVATE src/dc_script.c)
  target_compile_definitions(base PRIVATE "IJIM_SCRIPT_FILE=\"${IJIM_SCRIPT}\"")
endif()
option(IJIM_PROF "Perfil por muestreo cada 10 s (tools/perfil.py)" OFF)
if(IJIM_PROF)
  target_sources(base PRIVATE src/dc_prof.c)
  target_compile_definitions(base PRIVATE IJIM_PROF=1)
  target_compile_options(base PRIVATE -g)
endif()
