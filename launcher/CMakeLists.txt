# Keep the launcher independent of native source changes. Both Debug and Release
# runtimes use the same release launcher, which embeds the production frontend.
find_program(NPM_EXECUTABLE NAMES npm.cmd REQUIRED)
set(install_stamp "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/.sludgemu-installed")
set(launcher_exe "${CMAKE_CURRENT_SOURCE_DIR}/src-tauri/target/release/sludgemu-launcher.exe")
set(bin_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
if(CMAKE_CONFIGURATION_TYPES)
    string(APPEND bin_dir "/$<CONFIG>")
endif()

# Use call so the batch shims return to the generated build commands on Windows.
add_custom_command(OUTPUT "${install_stamp}"
    COMMAND cmd /C call "${NPM_EXECUTABLE}" ci --ignore-scripts
    COMMAND ${CMAKE_COMMAND} -E touch "${install_stamp}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS package.json package-lock.json
    COMMENT "Installing launcher dependencies"
    VERBATIM)

file(GLOB_RECURSE sources CONFIGURE_DEPENDS LIST_DIRECTORIES false
    src/* src-tauri/src/* src-tauri/capabilities/* src-tauri/icons/*)
# A removed file no longer appears in DEPENDS. Track the list itself as well.
file(CONFIGURE OUTPUT launcher-inputs.txt CONTENT "@sources@" @ONLY)
add_custom_command(OUTPUT "${launcher_exe}"
    # MSBuild exports clang's headers in INCLUDE. Cargo's native dependencies
    # must use the matching compiler, not cl.exe with those headers.
    COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CXX=${CMAKE_CXX_COMPILER}"
        "CARGO_TARGET_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src-tauri/target"
        cmd /C call "node_modules\\.bin\\tauri.cmd" build --no-bundle
    COMMAND ${CMAKE_COMMAND} -E touch_nocreate "${launcher_exe}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS "${install_stamp}" "${CMAKE_CURRENT_BINARY_DIR}/launcher-inputs.txt" ${sources}
        index.html vite.config.ts tsconfig.json scripts/check-bundle.mjs
        src-tauri/Cargo.toml src-tauri/Cargo.lock src-tauri/build.rs src-tauri/tauri.conf.json
        ../assets/icons/sludgemu16.png ../assets/icons/sludgemu32.png ../assets/icons/sludgemu64.png ../assets/icons/sludgemu128.png
    COMMENT "Building sludgemu launcher"
    VERBATIM)

add_custom_command(OUTPUT "${bin_dir}/sludgemu-launcher.exe"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${bin_dir}"
    COMMAND ${CMAKE_COMMAND} -E copy "${launcher_exe}" "${bin_dir}"
    DEPENDS "${launcher_exe}"
    COMMENT "Copying launcher next to sludgemu.exe"
    VERBATIM)
add_custom_target(sludgemu-launcher DEPENDS "${bin_dir}/sludgemu-launcher.exe")

# Optional, isolated desktop broker. Its absence never prevents offline launches.
find_program(DOTNET_EXECUTABLE dotnet)
if(DOTNET_EXECUTABLE)
    execute_process(COMMAND "${DOTNET_EXECUTABLE}" --version OUTPUT_VARIABLE dotnet_version
        OUTPUT_STRIP_TRAILING_WHITESPACE)
endif()
if(dotnet_version VERSION_GREATER_EQUAL 10)
    set(broker_dir "${PROJECT_SOURCE_DIR}/account")
    set(broker_output "${bin_dir}/account")
    set(broker_files)
    foreach(ext exe dll deps.json runtimeconfig.json)
        list(APPEND broker_files "${broker_output}/SludgeMu.Account.${ext}")
    endforeach()
    add_custom_command(OUTPUT ${broker_files}
        COMMAND "${DOTNET_EXECUTABLE}" publish "${broker_dir}/SludgeMu.Account.csproj"
            --configuration Release --no-self-contained --artifacts-path "${CMAKE_CURRENT_BINARY_DIR}/account"
            --output "${broker_output}" -p:DebugType=None
        DEPENDS "${broker_dir}/SludgeMu.Account.csproj" "${broker_dir}/OAuth.cs" "${broker_dir}/Program.cs"
        COMMENT "Publishing Microsoft account broker" VERBATIM)
    add_custom_target(launcher-account DEPENDS ${broker_files})
    add_dependencies(sludgemu-launcher launcher-account)
else()
    message(STATUS "Launcher Microsoft sign-in unavailable: .NET 10 SDK or newer required")
endif()
