add_executable(fruit_tests
  test_geometry.cpp
  test_mesh.cpp
  test_slicer.cpp
  test_islands.cpp
  test_hollow.cpp
  test_drain.cpp
  test_hollow_print.cpp
  test_calibration.cpp
  test_points.cpp
  test_fresh_edges.cpp
  test_tip_edges.cpp
  test_closings.cpp
  test_detail_room.cpp
  test_tree.cpp
  test_full_raft.cpp
  test_raft_spec.cpp
  test_orient.cpp
  test_fit.cpp
  test_safety.cpp
  test_raster.cpp
  test_goo.cpp
  test_jobs.cpp
  test_api.cpp
  test_model.cpp
  test_repair.cpp
  test_ops.cpp
  test_flatfaces.cpp
  test_stability.cpp
)
target_include_directories(fruit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})  # ProcessTemp.h
target_link_libraries(fruit_tests PRIVATE fruit_core miniz Catch2::Catch2WithMain)
if(FRUIT_WIFI)
  # Wi-Fi sending, against the mock printer on loopback.
  target_sources(fruit_tests PRIVATE test_net.cpp)
  target_link_libraries(fruit_tests PRIVATE fruit_net_cli fruit_net_mock)
endif()
fruit_windows_exe(fruit_tests)
include(${catch2_SOURCE_DIR}/extras/Catch.cmake)
catch_discover_tests(fruit_tests)

# The desktop app's logic that needs no window (FRUIT_BUILD_APP=ON only).
if(FRUIT_BUILD_APP)
  add_executable(fruit_gui_tests gui/test_document.cpp gui/test_orient_logic.cpp gui/test_supports_logic.cpp
    gui/test_layers_logic.cpp gui/test_print_logic.cpp gui/test_calibration_logic.cpp gui/test_jobfile_logic.cpp
    gui/test_settings_logic.cpp gui/test_resins_logic.cpp gui/test_plates_logic.cpp gui/test_fit_logic.cpp gui/test_ab_logic.cpp gui/test_goo_tools_logic.cpp gui/test_hollow_logic.cpp gui/test_repair_logic.cpp gui/test_placing_logic.cpp gui/test_workspace_logic.cpp gui/test_parts_logic.cpp gui/test_mirror_logic.cpp gui/test_measure_logic.cpp gui/test_parts_tools_logic.cpp gui/test_shape_tools_logic.cpp gui/test_tools_layout.cpp gui/test_jobs_logic.cpp gui/test_lay_face_logic.cpp gui/test_quick_support_logic.cpp gui/test_supports_per_part.cpp gui/test_raft_presets_logic.cpp gui/test_risk_logic.cpp gui/test_home_logic.cpp gui/test_slicing_settings_logic.cpp gui/test_job_name_logic.cpp gui/test_plate_marks.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Document.cpp ${PROJECT_SOURCE_DIR}/src/gui/Parts.cpp ${PROJECT_SOURCE_DIR}/src/gui/PartsTools.cpp ${PROJECT_SOURCE_DIR}/src/gui/Collisions.cpp ${PROJECT_SOURCE_DIR}/src/gui/Orient.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Supports.cpp ${PROJECT_SOURCE_DIR}/src/gui/Layers.cpp ${PROJECT_SOURCE_DIR}/src/gui/Risk.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Print.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Calibration.cpp ${PROJECT_SOURCE_DIR}/src/gui/JobFile.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/JobPicture.cpp ${PROJECT_SOURCE_DIR}/src/gui/Home.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Preferences.cpp ${PROJECT_SOURCE_DIR}/src/gui/Setup.cpp ${PROJECT_SOURCE_DIR}/src/gui/RaftPresets.cpp ${PROJECT_SOURCE_DIR}/src/gui/RaftPreview.cpp ${PROJECT_SOURCE_DIR}/src/gui/SlicingSettings.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Resins.cpp ${PROJECT_SOURCE_DIR}/src/gui/Plates.cpp ${PROJECT_SOURCE_DIR}/src/gui/PlateMarks.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Fit.cpp ${PROJECT_SOURCE_DIR}/src/gui/ABTest.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/GooTools.cpp ${PROJECT_SOURCE_DIR}/src/gui/Hollows.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Repairs.cpp ${PROJECT_SOURCE_DIR}/src/gui/Placing.cpp ${PROJECT_SOURCE_DIR}/src/gui/Arranging.cpp ${PROJECT_SOURCE_DIR}/src/gui/Measure.cpp ${PROJECT_SOURCE_DIR}/src/gui/ShapeTools.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/LayFace.cpp ${PROJECT_SOURCE_DIR}/src/gui/Navigation.cpp ${PROJECT_SOURCE_DIR}/src/gui/ViewCube.cpp ${PROJECT_SOURCE_DIR}/src/gui/ToolsLayout.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/view3d/Camera.cpp
    ${PROJECT_SOURCE_DIR}/src/gui/Jobs.cpp ${PROJECT_SOURCE_DIR}/src/gui/Log.cpp)
  target_include_directories(fruit_gui_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/gui ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(fruit_gui_tests PRIVATE fruit_core fruit_licences miniz Catch2::Catch2WithMain)
  if(FRUIT_WIFI)
    target_sources(fruit_gui_tests PRIVATE gui/test_send_logic.cpp ${PROJECT_SOURCE_DIR}/src/gui/Send.cpp)
    target_link_libraries(fruit_gui_tests PRIVATE fruit_net fruit_net_mock)
  endif()
  fruit_windows_exe(fruit_gui_tests)
  catch_discover_tests(fruit_gui_tests)
  if(APPLE)
    add_test(NAME "macOS: Finder knows a .fruitjob file as a FruitSlicer job, in the copy you use only"
      COMMAND ${CMAKE_COMMAND} "-DPLIST=$<TARGET_BUNDLE_CONTENT_DIR:fruitslicer_app>/Info.plist"
              "-DOWNS=$<BOOL:${FRUIT_OPENS_JOB_FILES}>" -P ${CMAKE_CURRENT_SOURCE_DIR}/macos/check_document_types.cmake)
  endif()
endif()
