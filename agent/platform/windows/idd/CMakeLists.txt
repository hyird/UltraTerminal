set(ULTRATERIMAL_WDK_ROOT "" CACHE PATH "Path to Windows WDK root (containing Include/wdf/umdf and Lib/wdf/umdf)")
set(ULTRATERIMAL_IDD_SIGN_SHA1 "" CACHE STRING "Optional certificate SHA1 thumbprint to sign ultraterimal_idd.dll and .cat")

set(_wdk_candidates)
if(ULTRATERIMAL_WDK_ROOT)
    list(APPEND _wdk_candidates "${ULTRATERIMAL_WDK_ROOT}")
else()
    list(APPEND _wdk_candidates "C:/Program Files (x86)/Windows Kits/10")
endif()

set(_wdk_root "")
set(_wdk_um_ver "")
foreach(_cand IN LISTS _wdk_candidates)
    if(EXISTS "${_cand}/Include/wdf/umdf/2.25/wdf.h"
       AND EXISTS "${_cand}/Include/wdf/umdf/2.23/wdf.h"
       AND EXISTS "${_cand}/Include/wdf/umdf/2.19/wdf.h")
        file(GLOB _idd_headers "${_cand}/Include/10.0.*/um/iddcx/1.6/IddCx.h")
        if(_idd_headers)
            list(SORT _idd_headers ORDER DESCENDING)
            list(GET _idd_headers 0 _idd_header)
            get_filename_component(_idd_dir "${_idd_header}" DIRECTORY)
            get_filename_component(_iddcx_dir "${_idd_dir}" DIRECTORY)
            get_filename_component(_um_dir "${_iddcx_dir}" DIRECTORY)
            get_filename_component(_ver_dir "${_um_dir}" DIRECTORY)
            get_filename_component(_wdk_um_ver "${_ver_dir}" NAME)
            if(EXISTS "${_cand}/Include/${_wdk_um_ver}/um/iddcx/1.2/IddCx.h"
               AND EXISTS "${_cand}/Include/${_wdk_um_ver}/um/iddcx/1.0/IddCx.h")
                set(_wdk_root "${_cand}")
                break()
            endif()
        endif()
    endif()
endforeach()

if(NOT _wdk_root)
    if(ULTRATERIMAL_WDK_ROOT)
        message(FATAL_ERROR "Explicit ULTRATERIMAL_WDK_ROOT='${ULTRATERIMAL_WDK_ROOT}' is missing required UMDF (2.19/2.23/2.25) or IddCx (1.0/1.2/1.6) headers")
    endif()
    message(STATUS "WDK (UMDF 2.19-2.25 + IddCx 1.0/1.2/1.6) not found; skipping ultraterimal-idd-driver target (set -DULTRATERIMAL_WDK_ROOT=... to enable)")
    return()
endif()

message(STATUS "Building Ultraterimal IDD drivers using WDK at ${_wdk_root} (SDK ${_wdk_um_ver}, Win10 1607 / Server 2016 through Win11 / Server 2025)")

function(_add_ultraterimal_idd_target target_name output_name umdf_minor iddcx_minor iddcx_min_required)
    add_library(${target_name} SHARED driver.cpp)
    set_target_properties(${target_name} PROPERTIES
        OUTPUT_NAME ${output_name}
        CXX_EXTENSIONS OFF)
    target_compile_features(${target_name} PRIVATE cxx_std_23)
    target_compile_definitions(${target_name} PRIVATE
        UNICODE _UNICODE _AMD64_
        UMDF_VERSION_MAJOR=2 UMDF_VERSION_MINOR=${umdf_minor}
        IDDCX_VERSION_MAJOR=1 IDDCX_VERSION_MINOR=${iddcx_minor})
    if(NOT "${iddcx_min_required}" STREQUAL "")
        target_compile_definitions(${target_name} PRIVATE IDDCX_MINIMUM_VERSION_REQUIRED=${iddcx_min_required})
    endif()
    target_compile_options(${target_name} PRIVATE /W3 /EHsc "$<$<CONFIG:Release>:/Gy;/Gw;/GF>")
    if(umdf_minor EQUAL 19)
        # WDK UMDF 2.19's WDF_DECLARE_CONTEXT_TYPE_WITH_NAME expands ContextName as PCHAR.
        target_compile_options(${target_name} PRIVATE /Zc:strictStrings-)
    endif()
    target_include_directories(${target_name} PRIVATE
        "${_wdk_root}/Include/wdf/umdf/2.${umdf_minor}"
        "${_wdk_root}/Include/${_wdk_um_ver}/um/iddcx/1.${iddcx_minor}"
        "${_wdk_root}/Include/${_wdk_um_ver}/um"
        "${_wdk_root}/Include/${_wdk_um_ver}/shared"
        "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_directories(${target_name} PRIVATE
        "${_wdk_root}/Lib/wdf/umdf/x64/2.${umdf_minor}"
        "${_wdk_root}/Lib/${_wdk_um_ver}/um/x64/iddcx/1.${iddcx_minor}"
        "${_wdk_root}/Lib/${_wdk_um_ver}/um/x64")
    target_link_libraries(${target_name} PRIVATE
        WdfDriverStubUm.lib iddcxstub.lib d3d11.lib dxgi.lib ole32.lib advapi32.lib kernel32.lib user32.lib ntdll.lib)
    target_link_options(${target_name} PRIVATE "$<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>")
endfunction()

# Tier 3: Windows 10 1607 / Windows Server 2016 / Windows 10 1703 (Build 14393-16298)
_add_ultraterimal_idd_target(ultraterimal-idd-driver-1607 ultraterimal_idd_1607 19 0 "")
# Tier 2: Windows 10 1709 (Build 16299-17133)
_add_ultraterimal_idd_target(ultraterimal-idd-driver-1709 ultraterimal_idd_1709 23 2 "")
# Tier 1: Windows 10 1803+, Server 2019/2022/2025, Windows 11 (Build 17134+; full IddCx 1.6 SysMem on 19041+)
_add_ultraterimal_idd_target(ultraterimal-idd-driver ultraterimal_idd 25 6 3)
add_dependencies(ultraterimal-idd-driver ultraterimal-idd-driver-1709 ultraterimal-idd-driver-1607)

set(_idd_stage_dir "${CMAKE_CURRENT_BINARY_DIR}/package")
find_program(_inf2cat_exe NAMES Inf2Cat.exe inf2cat.exe PATHS
    "${_wdk_root}/bin/${_wdk_um_ver}/x86"
    "${_wdk_root}/bin/x86"
    NO_DEFAULT_PATH
    REQUIRED)

file(GLOB _sdk_x64_bin_dirs "C:/Program Files (x86)/Windows Kits/10/bin/10.0.*/x64")
if(_sdk_x64_bin_dirs)
    list(SORT _sdk_x64_bin_dirs ORDER DESCENDING)
endif()
find_program(_signtool_exe signtool.exe PATHS
    "${_wdk_root}/bin/${_wdk_um_ver}/x64"
    "C:/Program Files (x86)/Windows Kits/10/bin/${_wdk_um_ver}/x64"
    ${_sdk_x64_bin_dirs}
    REQUIRED)
find_program(_powershell_exe NAMES pwsh powershell REQUIRED)

set(_idd_sign_args)
if(ULTRATERIMAL_IDD_SIGN_SHA1)
    set(_idd_sign_args -SignSha1 "${ULTRATERIMAL_IDD_SIGN_SHA1}")
endif()

set(_version_header "${PROJECT_SOURCE_DIR}/agent/config/version.config.h")
set(_idd_source_inf "${CMAKE_CURRENT_SOURCE_DIR}/ultraterimal_idd.inf")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_version_header}" "${_idd_source_inf}")
file(READ "${_version_header}" _version_header_text)
string(REGEX MATCH "kAgentVersion\\[\\][ \t]*=[ \t]*\"([0-9]+\\.[0-9]+\\.[0-9]+)" _version_match "${_version_header_text}")
if(NOT _version_match)
    message(FATAL_ERROR "Failed to parse kAgentVersion from ${_version_header}")
endif()
set(_idd_driver_version "${CMAKE_MATCH_1}.0")
string(TIMESTAMP _idd_driver_date "%m/%d/%Y" UTC)
file(READ "${_idd_source_inf}" _idd_inf_text)
string(REGEX REPLACE "(^|\r?\n)DriverVer=[^\r\n]*" "\\1DriverVer=${_idd_driver_date},${_idd_driver_version}" _idd_inf_updated "${_idd_inf_text}")
if(NOT _idd_inf_updated MATCHES "DriverVer=${_idd_driver_date},${_idd_driver_version}")
    message(FATAL_ERROR "Failed to update DriverVer in ${_idd_source_inf}")
endif()
set(_idd_configured_inf "${CMAKE_CURRENT_BINARY_DIR}/ultraterimal_idd.inf")
file(WRITE "${_idd_configured_inf}" "${_idd_inf_updated}")

add_custom_command(TARGET ultraterimal-idd-driver POST_BUILD
    COMMAND "${_powershell_exe}" -NoProfile -NonInteractive -ExecutionPolicy Bypass
        -File "${CMAKE_CURRENT_SOURCE_DIR}/stage_idd_package.ps1"
        -DllPath "$<TARGET_FILE:ultraterimal-idd-driver>"
        -Dll1709Path "$<TARGET_FILE:ultraterimal-idd-driver-1709>"
        -Dll1607Path "$<TARGET_FILE:ultraterimal-idd-driver-1607>"
        -InfPath "${_idd_configured_inf}"
        -StageDir "${_idd_stage_dir}"
        -Inf2CatExe "${_inf2cat_exe}"
        -SignToolExe "${_signtool_exe}"
        ${_idd_sign_args}
    COMMENT "Staging and signing Ultraterimal IDD driver package (${_idd_driver_version})")
