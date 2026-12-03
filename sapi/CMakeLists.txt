# The DECtalk USB SAPI 5 voices: dtusb_sapi.dll, built with MSVC as 32- and
# 64-bit (SAPI applications come in both), and its test.
enable_language(CXX)

set(DTUSB_SAPI_ENGINE engine.cpp unit.cpp text.cpp voices.cpp settings.cpp diagnostics.cpp)
set(DTUSB_SAPI_LIBS dtusb_static sapi ole32 advapi32 shell32 normaliz)

add_library(dtusb_sapi SHARED dtusb_sapi.cpp ${DTUSB_SAPI_ENGINE} dtusb_sapi.def)
target_link_libraries(dtusb_sapi PRIVATE ${DTUSB_SAPI_LIBS})
target_compile_definitions(dtusb_sapi PRIVATE UNICODE _UNICODE)
target_compile_options(dtusb_sapi PRIVATE /EHsc /W3)
set_target_properties(dtusb_sapi PROPERTIES PREFIX "")

add_executable(sapitest sapitest.cpp ${DTUSB_SAPI_ENGINE})
target_link_libraries(sapitest PRIVATE ${DTUSB_SAPI_LIBS})
target_compile_definitions(sapitest PRIVATE UNICODE _UNICODE)
target_compile_options(sapitest PRIVATE /EHsc /W3)
# through Windows' own SAPI, with a voice registered for this user only
add_executable(sapivoice sapivoice.cpp)
target_link_libraries(sapivoice PRIVATE sapi ole32 advapi32)
target_compile_definitions(sapivoice PRIVATE UNICODE _UNICODE)
target_compile_options(sapivoice PRIVATE /EHsc /W3)
# opens the settings window (settings.ps1, beside it) without a console
add_executable(dtusb_sapi_settings WIN32 settings_launcher.c)
target_compile_definitions(dtusb_sapi_settings PRIVATE UNICODE _UNICODE)

add_test(NAME sapisettings COMMAND powershell -NoProfile -ExecutionPolicy Bypass -STA
         -File ${CMAKE_CURRENT_SOURCE_DIR}/settings_test.ps1)
if(DTUSB_FIRMWARE_DIR)
  add_test(NAME sapi COMMAND sapitest ${DTUSB_FIRMWARE_DIR})
  add_test(NAME sapivoice COMMAND sapivoice $<TARGET_FILE:dtusb_sapi> ${DTUSB_FIRMWARE_DIR})
endif()
