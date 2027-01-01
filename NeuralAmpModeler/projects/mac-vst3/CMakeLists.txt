# CMakeLists per macOS (Command Line Tools, senza Xcode.app)
# Versione dedicata macOS: non tocca linux-vst3/CMakeLists.txt né linuxmain.cpp.
# NON usa i moduli SMTG (che richiedono Xcode.app): target plain CMake.
cmake_minimum_required(VERSION 3.25)
set(PROJECT_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(PLUGIN_ROOT "${PROJECT_ROOT}/NeuralAmpModeler")
set(IPLUG2_ROOT "${PROJECT_ROOT}/iPlug2")
set(VST3_SDK_ROOT "${IPLUG2_ROOT}/Dependencies/IPlug/VST3_SDK")
set(NAM_CORE_ROOT "${PROJECT_ROOT}/NeuralAmpModelerCore")
set(AUDIO_DSP_TOOLS_ROOT "${PROJECT_ROOT}/AudioDSPTools")
file(STRINGS "${PLUGIN_ROOT}/config.h" PLUG_VERSION_LINE REGEX "^#define PLUG_VERSION_STR ")
string(REGEX REPLACE "^#define PLUG_VERSION_STR \"([0-9]+\\.[0-9]+\\.[0-9]+).*" "\\1" PLUG_VERSION "${PLUG_VERSION_LINE}")
project(NAMOnSteroids-macOS VERSION ${PLUG_VERSION} LANGUAGES C CXX OBJC)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OSX_DEPLOYMENT_TARGET 10.15)
set(CMAKE_MACOSX_RPATH 1)

add_library(pluginterfaces STATIC
  "${VST3_SDK_ROOT}/pluginterfaces/base/coreiids.cpp"
  "${VST3_SDK_ROOT}/pluginterfaces/base/funknown.cpp"
  "${VST3_SDK_ROOT}/pluginterfaces/base/conststringtable.cpp"
  "${VST3_SDK_ROOT}/pluginterfaces/base/ustring.cpp")
add_library(public_sdk_common STATIC
  "${VST3_SDK_ROOT}/public.sdk/source/common/readfile.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/openurl.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/pluginview.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/memorystream.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/commoniids.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/commonstringconvert.cpp"
  "${VST3_SDK_ROOT}/base/source/baseiids.cpp"
  "${VST3_SDK_ROOT}/base/source/fbuffer.cpp"
  "${VST3_SDK_ROOT}/base/source/fdebug.cpp"
  "${VST3_SDK_ROOT}/base/source/fdynlib.cpp"
  "${VST3_SDK_ROOT}/base/source/fobject.cpp"
  "${VST3_SDK_ROOT}/base/source/fstreamer.cpp"
  "${VST3_SDK_ROOT}/base/source/fstring.cpp"
  "${VST3_SDK_ROOT}/base/source/updatehandler.cpp"
  "${VST3_SDK_ROOT}/base/thread/source/fcondition.cpp"
  "${VST3_SDK_ROOT}/base/thread/source/flock.cpp")
add_library(sdk STATIC
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstparameters.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstbus.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstcomponent.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstsinglecomponenteffect.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstinitiids.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstpresetfile.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstcomponentbase.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstaudioeffect.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstnoteexpressiontypes.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstrepresentation.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst3stdsdk.cpp"
  # Entry point macOS: module init + factory (NO linuxmain.cpp / dllmain.cpp)
  # macmain.cpp NON va in questa libreria statica. Il linker estrae un member di
  # un archive solo se qualcos'altro referenzia un simbolo che quel member
  # definisce; bundleEntry/bundleExit non sono mai referenziati a link-time
  # (l'host li risolve a runtime con CFBundleGetFunctionPointerForName), quindi
  # il member veniva scartato e i due symbol non arrivavano nel bundle. Il
  # loader host del SDK (public.sdk/source/vst/hosting/module_mac.mm:117,
  # "bundleEntry is mandatory") rifiutava cosi' il modulo prima di ogni chiamata
  # VST3: il plugin non era elencato da Ableton/Cubase/Reaper/pluginval, mentre
  # PatchWork (dlopen + GetPluginFactory direttamente) funzionava.
  # macmain.cpp viene compilato come sorgente del target: vedi PLUGIN_SOURCES.
  "${VST3_SDK_ROOT}/public.sdk/source/main/moduleinit.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/main/pluginfactory.cpp")
foreach(lib pluginterfaces public_sdk_common sdk)
  target_include_directories(${lib} PRIVATE
    "${VST3_SDK_ROOT}"
    "${VST3_SDK_ROOT}/pluginterfaces"
    "${VST3_SDK_ROOT}/public.sdk/source/common"
    "${VST3_SDK_ROOT}/public.sdk/source/vst"
    "${VST3_SDK_ROOT}/public.sdk/source/main")
  target_compile_options(${lib} PRIVATE -stdlib=libc++ -fvisibility=hidden)
  target_compile_definitions(${lib} PRIVATE VST3_API)
endforeach()
target_link_libraries(sdk PUBLIC pluginterfaces public_sdk_common)

find_package(Threads REQUIRED)
file(GLOB NAM_CORE_SOURCES
  "${NAM_CORE_ROOT}/NAM/*.cpp"
  "${NAM_CORE_ROOT}/NAM/*.c"
  "${NAM_CORE_ROOT}/NAM/*/*.cpp")
set(PLUGIN_SOURCES
  "${PLUGIN_ROOT}/NeuralAmpModeler.cpp"
  "${PLUGIN_ROOT}/Tone3000Client.cpp"
  "${PLUGIN_ROOT}/ToneStack.cpp"
  "${IPLUG2_ROOT}/IPlug/IPlugAPIBase.cpp"
  "${IPLUG2_ROOT}/IPlug/IPlugParameter.cpp"
  "${IPLUG2_ROOT}/IPlug/IPlugPaths.cpp"
  "${IPLUG2_ROOT}/IPlug/IPlugPaths.mm"
  "${IPLUG2_ROOT}/IPlug/IPlugPluginBase.cpp"
  "${IPLUG2_ROOT}/IPlug/IPlugProcessor.cpp"
  "${IPLUG2_ROOT}/IPlug/IPlugTimer.cpp"
  "${IPLUG2_ROOT}/IPlug/VST3/IPlugVST3.cpp"
  "${IPLUG2_ROOT}/IPlug/VST3/IPlugVST3_Controller.cpp"
  "${IPLUG2_ROOT}/IPlug/VST3/IPlugVST3_ProcessorBase.cpp"
  # Entry point macOS: definisce bundleEntry/bundleExit, che il loader host del
  # SDK richiede come export obbligatori (public.sdk/source/vst/hosting/
  # module_mac.mm). Come sorgente del target e NON dentro libsdk.a, altrimenti
  # il linker scarta il member perche' nessun simbolo viene referenziato a
  # link-time. Il file dichiara InitModule/DeinitModule, che iPlug2 gia'
  # fornisce con la stessa firma C++.
  "${VST3_SDK_ROOT}/public.sdk/source/main/macmain.cpp"
  # GUI: NanoVG + Cocoa backend
  "${IPLUG2_ROOT}/IGraphics/IGraphics.cpp"
  "${IPLUG2_ROOT}/IGraphics/IControl.cpp"
  "${IPLUG2_ROOT}/IGraphics/Controls/IPopupMenuControl.cpp"
  "${IPLUG2_ROOT}/IGraphics/Controls/ITextEntryControl.cpp"
  "${IPLUG2_ROOT}/IGraphics/IGraphicsEditorDelegate.cpp"
  "${IPLUG2_ROOT}/IGraphics/Controls/IControls.cpp"
  "${IPLUG2_ROOT}/IGraphics/Platforms/IGraphicsMac.mm"
  "${IPLUG2_ROOT}/IGraphics/Platforms/IGraphicsMac_view.mm"
  "${IPLUG2_ROOT}/IGraphics/Platforms/IGraphicsCoreText.mm"
  "${IPLUG2_ROOT}/IGraphics/Drawing/IGraphicsNanoVG_src.m"
  "${AUDIO_DSP_TOOLS_ROOT}/dsp/dsp.cpp"
  "${AUDIO_DSP_TOOLS_ROOT}/dsp/ImpulseResponse.cpp"
  "${AUDIO_DSP_TOOLS_ROOT}/dsp/NoiseGate.cpp"
  "${AUDIO_DSP_TOOLS_ROOT}/dsp/RecursiveLinearFilter.cpp"
  "${AUDIO_DSP_TOOLS_ROOT}/dsp/wav.cpp"
  ${NAM_CORE_SOURCES})
add_library(NAMOnSteroids MODULE ${PLUGIN_SOURCES})
set_target_properties(NAMOnSteroids PROPERTIES PREFIX "" SUFFIX ".vst3" OUTPUT_NAME "NAM On Steroids" BUNDLE TRUE BUNDLE_EXTENSION "vst3")
set_source_files_properties(
  "${IPLUG2_ROOT}/IGraphics/Drawing/IGraphicsNanoVG_src.m"
  PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-comma")
add_custom_command(TARGET NAMOnSteroids POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
    "$<TARGET_BUNDLE_DIR:NAMOnSteroids>/Contents/Info.plist"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/PkgInfo"
    "$<TARGET_BUNDLE_DIR:NAMOnSteroids>/Contents/PkgInfo"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${PLUGIN_ROOT}/resources/img"
    "$<TARGET_BUNDLE_DIR:NAMOnSteroids>/Contents/Resources"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${PLUGIN_ROOT}/resources/fonts"
    "$<TARGET_BUNDLE_DIR:NAMOnSteroids>/Contents/Resources"
  # Strip + ri-firma. ld64 firma il bundle in modo ad-hoc durante il link, quindi
  # strip (che tocca il binary) invalida quella firma e va ri-applicata. codesign
  # deve essere l'ULTIMO comando del blocco perche' la firma copre anche le
  # risorse copiaate sopra: strip -> risorse -> codesign, in questo ordine.
  # Verificato con pluginval sul bundle cosi' prodotto: SUCCESS.
  COMMAND strip -S -x "$<TARGET_BUNDLE_DIR:NAMOnSteroids>/Contents/MacOS/NAM On Steroids"
  COMMAND codesign --force --sign - "$<TARGET_BUNDLE_DIR:NAMOnSteroids>")

target_compile_definitions(NAMOnSteroids PRIVATE VST3_API IGRAPHICS_NANOVG IGRAPHICS_METAL OS_MAC NAM_ENABLE_A2_FAST)
target_include_directories(NAMOnSteroids PRIVATE
  "${PLUGIN_ROOT}" "${IPLUG2_ROOT}" "${IPLUG2_ROOT}/IPlug" "${IPLUG2_ROOT}/IPlug/Extras"
  "${IPLUG2_ROOT}/IPlug/VST3" "${IPLUG2_ROOT}/IGraphics" "${IPLUG2_ROOT}/IGraphics/Drawing"
  "${IPLUG2_ROOT}/IGraphics/Controls" "${IPLUG2_ROOT}/IGraphics/Extras" "${IPLUG2_ROOT}/WDL"
  "${IPLUG2_ROOT}/Dependencies/IGraphics/NanoVG/src"
  "${IPLUG2_ROOT}/Dependencies/IGraphics/MetalNanoVG/src"
  "${IPLUG2_ROOT}/Dependencies/IGraphics/STB"
  "${VST3_SDK_ROOT}" "${VST3_SDK_ROOT}/pluginterfaces"
  "${IPLUG2_ROOT}/Dependencies/IGraphics/NanoSVG/src"
  "${IPLUG2_ROOT}/IGraphics/Platforms"
  "${VST3_SDK_ROOT}/public.sdk/source/common" "${VST3_SDK_ROOT}/public.sdk/source/vst"
  "${VST3_SDK_ROOT}/public.sdk/source/main"
  "${NAM_CORE_ROOT}" "${NAM_CORE_ROOT}/NAM" "${NAM_CORE_ROOT}/Dependencies/eigen"
  "${NAM_CORE_ROOT}/Dependencies/nlohmann"
  "${AUDIO_DSP_TOOLS_ROOT}" "${AUDIO_DSP_TOOLS_ROOT}/dsp" "${AUDIO_DSP_TOOLS_ROOT}/Dependencies/eigen")
target_link_libraries(NAMOnSteroids PRIVATE sdk Threads::Threads
  "-framework Cocoa" "-framework Carbon" "-framework CoreFoundation" "-framework QuartzCore" "-framework Metal" "-framework CoreText;-framework Accelerate")
target_compile_options(NAMOnSteroids PRIVATE
  -stdlib=libc++ -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
  -Wno-deprecated-declarations $<$<COMPILE_LANGUAGE:CXX>:-include cstdlib> $<$<CONFIG:Release>:-O3>
  # Xcode Release defaults that plain CMake misses: hidden visibility (only the 3
  # VST3 entry points stay exported — they carry explicit visibility("default"))
  # and dead-code stripping. Closes the __LINKEDIT and __TEXT bloat vs the Xcode build.
  -fvisibility=hidden)
target_link_options(NAMOnSteroids PRIVATE "-Wl,-dead_strip")
