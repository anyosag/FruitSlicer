# The FruitSlicer desktop app: SDL3 window, OpenGL 3.3 core, Dear ImGui.

# Inter, embedded so the app needs no font files at run time.
set(FRUIT_FONTS Regular Medium SemiBold Bold)
set(font_sources)
foreach(w ${FRUIT_FONTS})
  set(src ${inter_SOURCE_DIR}/extras/ttf/Inter-${w}.ttf)
  set(out ${CMAKE_CURRENT_BINARY_DIR}/font_inter_${w}.cpp)
  string(TOLOWER ${w} lw)
  add_custom_command(OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -DIN=${src} -DOUT=${out} -DNAME=kFontInter_${lw} -P ${PROJECT_SOURCE_DIR}/cmake/Bin2Cpp.cmake
    DEPENDS ${src} ${PROJECT_SOURCE_DIR}/cmake/Bin2Cpp.cmake
    COMMENT "Embedding Inter ${w}")
  list(APPEND font_sources ${out})
endforeach()

# The licence texts of FruitSlicer and of everything built into the app,
# embedded from the files this build uses (shown under About).
set(FRUIT_LICENCE_FILES
  fruitslicer ${PROJECT_SOURCE_DIR}/LICENSE
  clipper2 ${clipper2_SOURCE_DIR}/LICENSE
  manifold ${manifold_SOURCE_DIR}/LICENSE
  json ${json_SOURCE_DIR}/LICENSE.MIT
  miniz ${miniz_SOURCE_DIR}/LICENSE
  pugixml ${pugixml_SOURCE_DIR}/LICENSE.md
  sdl3 ${sdl3_SOURCE_DIR}/LICENSE.txt
  sdl3_yuv2rgb ${sdl3_SOURCE_DIR}/src/video/yuv2rgb/LICENSE
  imgui ${imgui_SOURCE_DIR}/LICENSE.txt
  glad ${PROJECT_SOURCE_DIR}/third_party/glad/LICENSES.txt
  inter ${inter_SOURCE_DIR}/LICENSE.txt)
if(FRUIT_WIFI)
  list(APPEND FRUIT_LICENCE_FILES httplib ${httplib_SOURCE_DIR}/LICENSE)
endif()
set(licence_sources)
list(LENGTH FRUIT_LICENCE_FILES n)
math(EXPR last "${n} - 1")
foreach(i RANGE 0 ${last} 2)
  math(EXPR j "${i} + 1")
  list(GET FRUIT_LICENCE_FILES ${i} id)
  list(GET FRUIT_LICENCE_FILES ${j} src)
  if(NOT EXISTS ${src})
    message(FATAL_ERROR "licence file missing: ${src}")
  endif()
  set(out ${CMAKE_CURRENT_BINARY_DIR}/licence_${id}.cpp)
  add_custom_command(OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -DIN=${src} -DOUT=${out} -DNAME=kLicence_${id} -P ${PROJECT_SOURCE_DIR}/cmake/Bin2Cpp.cmake
    DEPENDS ${src} ${PROJECT_SOURCE_DIR}/cmake/Bin2Cpp.cmake
    COMMENT "Embedding the ${id} licence")
  list(APPEND licence_sources ${out})
endforeach()
add_library(fruit_licences STATIC Licences.cpp ${licence_sources})
target_include_directories(fruit_licences PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

set(app_sources
  main.cpp
  ABTest.cpp
  App.cpp
  AppParts.cpp
  AppPartsTools.cpp
  AppRisk.cpp
  PartsTools.cpp
  Arranging.cpp
  Collisions.cpp
  screens/PartsToolPanels.cpp
  screens/CollisionsTab.cpp
  Calibration.cpp
  Capture.cpp
  Dialogs.cpp
  Document.cpp
  Fit.cpp
  GooTools.cpp
  Hollows.cpp
  Repairs.cpp
  screens/MirrorTool.cpp
  screens/MeasureTool.cpp
  # On plate: lay a flat face on the plate
  LayFace.cpp
  AppLayFace.cpp
  screens/OnPlateTool.cpp
  # Cut, Label and Combine
  ShapeTools.cpp
  AppShape.cpp
  screens/ShapeToolPanels.cpp
  Icons.cpp
  Home.cpp
  JobFile.cpp
  JobPicture.cpp
  Jobs.cpp
  Layers.cpp
  Log.cpp
  Navigation.cpp
  ToolsLayout.cpp
  ViewCube.cpp
  Orient.cpp
  Parts.cpp
  Placing.cpp
  Measure.cpp
  Plates.cpp
  PlateMarks.cpp
  Preferences.cpp
  RaftPresets.cpp
  RaftPreview.cpp
  SlicingSettings.cpp
  Print.cpp
  Resins.cpp
  Risk.cpp
  Setup.cpp
  Script.cpp
  Supports.cpp
  Theme.cpp
  Widgets.cpp
  screens/ABScreens.cpp
  screens/AboutScreen.cpp
  screens/CalibrateScreens.cpp
  screens/HollowScreen.cpp
  screens/HomeScreen.cpp
  screens/JobDialogs.cpp
  screens/JobPanel.cpp
  screens/JobScreen.cpp
  screens/LayersStep.cpp
  screens/PartsList.cpp
  screens/PlaceHandles.cpp
  screens/PlateScreens.cpp
  screens/PrintStep.cpp
  screens/ResinsScreen.cpp
  screens/SettingsScreens.cpp
  screens/SupportsAdvanced.cpp
  screens/SupportsRaft.cpp
  screens/SlicingPages.cpp
  screens/OrientStep.cpp
  screens/RiskParts.cpp
  screens/SupportsStep.cpp
  screens/ToolsScreens.cpp
  screens/TipEdit.cpp
  screens/Workspace.cpp
  view3d/Camera.cpp
  view3d/Renderer.cpp
  platform/Platform.cpp
  ${font_sources})
if(FRUIT_WIFI)
  list(APPEND app_sources Send.cpp screens/SendDialog.cpp)
endif()
if(APPLE)
  list(APPEND app_sources platform/PlatformMac.mm macos/FruitSlicer.icns)
  set_source_files_properties(platform/PlatformMac.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
elseif(WIN32)
  # Windows: its platform pieces, the icon and version Explorer shows, and
  # the manifest (common controls, the Windows versions it is written for).
  set(FRUIT_ICO ${CMAKE_CURRENT_SOURCE_DIR}/windows/FruitSlicer.ico)
  configure_file(windows/FruitSlicer.rc.in ${CMAKE_CURRENT_BINARY_DIR}/FruitSlicer.rc @ONLY)
  list(APPEND app_sources platform/PlatformWin.cpp windows/FruitSlicer.manifest ${CMAKE_CURRENT_BINARY_DIR}/FruitSlicer.rc)
endif()

add_executable(fruitslicer_app ${app_sources})
fruit_windows_exe(fruitslicer_app)
target_include_directories(fruitslicer_app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(fruitslicer_app PRIVATE GL_SILENCE_DEPRECATION FRUIT_VERSION="${PROJECT_VERSION}")
target_link_libraries(fruitslicer_app PRIVATE fruit_core fruit_imgui fruit_glad fruit_licences miniz)
if(FRUIT_WIFI)
  # fruit_net_mock: an SDCP printer on loopback, started only by scripted runs
  # ({"mock_printer": true}) so the Wi-Fi screens can be captured without a printer.
  target_link_libraries(fruitslicer_app PRIVATE fruit_net fruit_net_mock)
endif()

# The licence texts of everything compiled into the app travel with it, as
# the MIT, Apache and OFL licences ask: inside the macOS bundle, and in a
# Licenses folder beside the Windows exe. `out` gets the copy commands.
set(fruit_shipped_licences
  FruitSlicer ${PROJECT_SOURCE_DIR}/LICENSE
  Clipper2 ${clipper2_SOURCE_DIR}/LICENSE
  Manifold ${manifold_SOURCE_DIR}/LICENSE
  nlohmann-json ${json_SOURCE_DIR}/LICENSE.MIT
  SDL3 ${sdl3_SOURCE_DIR}/LICENSE.txt
  DearImGui ${imgui_SOURCE_DIR}/LICENSE.txt
  glad ${PROJECT_SOURCE_DIR}/third_party/glad/LICENSES.txt
  miniz ${miniz_SOURCE_DIR}/LICENSE
  pugixml ${pugixml_SOURCE_DIR}/LICENSE.md
  Inter ${inter_SOURCE_DIR}/LICENSE.txt)
if(FRUIT_WIFI)
  list(APPEND fruit_shipped_licences cpp-httplib ${httplib_SOURCE_DIR}/LICENSE)
endif()
function(fruit_copy_licences dir out)
  set(licences ${fruit_shipped_licences})
  set(cmds)
  while(licences)
    list(POP_FRONT licences name file)
    list(APPEND cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different ${file} ${dir}/${name}.txt)
  endwhile()
  set(${out} ${cmds} PARENT_SCOPE)
endfunction()

if(APPLE)
  set_source_files_properties(macos/FruitSlicer.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
  # Finder picks the app for a file by its identity, then any copy with that
  # identity, so the copy built with FRUIT_OPENS_JOB_FILES is FruitSlicer
  # itself: it declares the job file type (.fruitjob, "FruitSlicer job", the
  # document icon macOS draws from the app's) and owns it, and is listed under
  # Open With for STL, OBJ and 3MF. Every other copy (tests, CI, other
  # branches) is FruitSlicer's ".dev" and leaves every file alone, so it can
  # never be the one a double-click opens.
  if(FRUIT_OPENS_JOB_FILES)
    set(fruit_bundle_id io.github.anyosag.fruitslicer)
    set(FRUIT_DOCUMENT_TYPES [=[  <key>UTExportedTypeDeclarations</key>
  <array>
    <dict>
      <key>UTTypeIdentifier</key>
      <string>io.github.anyosag.fruitslicer.job</string>
      <key>UTTypeDescription</key>
      <string>FruitSlicer job</string>
      <key>UTTypeConformsTo</key>
      <array>
        <string>public.data</string>
        <string>public.content</string>
      </array>
      <key>UTTypeTagSpecification</key>
      <dict>
        <key>public.filename-extension</key>
        <array>
          <string>fruitjob</string>
        </array>
      </dict>
    </dict>
  </array>
  <key>CFBundleDocumentTypes</key>
  <array>
    <dict>
      <key>CFBundleTypeName</key>
      <string>FruitSlicer job</string>
      <key>CFBundleTypeRole</key>
      <string>Editor</string>
      <key>LSHandlerRank</key>
      <string>Owner</string>
      <key>LSItemContentTypes</key>
      <array>
        <string>io.github.anyosag.fruitslicer.job</string>
      </array>
      <key>CFBundleTypeIconSystemGenerated</key>
      <integer>1</integer>
    </dict>
    <dict>
      <key>CFBundleTypeName</key>
      <string>3D model</string>
      <key>CFBundleTypeRole</key>
      <string>Viewer</string>
      <key>LSHandlerRank</key>
      <string>Alternate</string>
      <key>CFBundleTypeExtensions</key>
      <array>
        <string>stl</string>
        <string>obj</string>
        <string>3mf</string>
      </array>
    </dict>
  </array>]=])
  else()
    set(fruit_bundle_id io.github.anyosag.fruitslicer.dev)
    set(FRUIT_DOCUMENT_TYPES "")
  endif()
  set_target_properties(fruitslicer_app PROPERTIES
    OUTPUT_NAME FruitSlicer
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/macos/Info.plist.in
    MACOSX_BUNDLE_BUNDLE_NAME FruitSlicer
    MACOSX_BUNDLE_GUI_IDENTIFIER ${fruit_bundle_id}
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_ICON_FILE FruitSlicer.icns)
  target_link_libraries(fruitslicer_app PRIVATE "-framework Foundation" "-framework AppKit")

  set(lic_dir "$<TARGET_BUNDLE_CONTENT_DIR:fruitslicer_app>/Resources/Licenses")
  fruit_copy_licences("${lic_dir}" copy_licences)
  # Signed ad hoc after every build, so the bundle (resources included) is
  # sealed. Without a Developer ID, macOS asks once before the first launch.
  add_custom_command(TARGET fruitslicer_app POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${lic_dir}
    ${copy_licences}
    COMMAND codesign --force --sign - --timestamp=none $<TARGET_BUNDLE_DIR:fruitslicer_app>
    COMMENT "Adding licence texts and signing FruitSlicer.app"
    VERBATIM)
endif()

if(WIN32)
  # FruitSlicer.exe, a windowed program (no console window) that still starts
  # at main(), with the licence texts in Licenses\ beside it.
  set_target_properties(fruitslicer_app PROPERTIES OUTPUT_NAME FruitSlicer WIN32_EXECUTABLE TRUE)
  target_link_options(fruitslicer_app PRIVATE /ENTRY:mainCRTStartup)
  # USB drives and ejecting them (setupapi, cfgmgr32), Explorer (shell32, ole32).
  target_link_libraries(fruitslicer_app PRIVATE setupapi cfgmgr32 shell32 ole32)
  set(lic_dir "$<TARGET_FILE_DIR:fruitslicer_app>/Licenses")
  fruit_copy_licences("${lic_dir}" copy_licences)
  add_custom_command(TARGET fruitslicer_app POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${lic_dir}
    ${copy_licences}
    COMMENT "Adding licence texts beside FruitSlicer.exe"
    VERBATIM)

  # The installer, where Inno Setup 6 is installed:
  #   cmake --build build --target fruitslicer_installer
  # writes FruitSlicer-Setup-<version>.exe into the build folder.
  set(pf86 "ProgramFiles(x86)")
  find_program(FRUIT_ISCC NAMES ISCC iscc PATHS "$ENV{${pf86}}/Inno Setup 6" "$ENV{ProgramFiles}/Inno Setup 6")
  if(FRUIT_ISCC)
    file(TO_NATIVE_PATH "${FRUIT_ICO}" FRUIT_ICO_NATIVE)
    configure_file(windows/FruitSlicer.iss.in ${CMAKE_CURRENT_BINARY_DIR}/FruitSlicer.iss @ONLY)
    add_custom_target(fruitslicer_installer
      COMMAND "${FRUIT_ISCC}" /Q "/DAppDir=$<SHELL_PATH:$<TARGET_FILE_DIR:fruitslicer_app>>"
              "/DOutDir=$<SHELL_PATH:${CMAKE_BINARY_DIR}>" "$<SHELL_PATH:${CMAKE_CURRENT_BINARY_DIR}/FruitSlicer.iss>"
      COMMENT "Making the FruitSlicer installer"
      VERBATIM)
    add_dependencies(fruitslicer_installer fruitslicer_app)
  endif()
endif()
