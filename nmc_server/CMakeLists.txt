cmake_minimum_required(VERSION 3.14) # Changed to 3.14 for broader FetchContent compatibility
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" NMC_VERSION_FILE LIMIT_COUNT 1)
if(NOT NMC_VERSION_FILE)
    set(NMC_VERSION_FILE "0.0.3")
endif()
string(STRIP "${NMC_VERSION_FILE}" NMC_VERSION_DEFAULT)
project(nmc_server VERSION ${NMC_VERSION_DEFAULT} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)
set(CMAKE_POLICY_VERSION_MINIMUM 3.14) # Ensure policies are consistent with CMAKE_MINIMUM_REQUIRED
set(NMC_SERVER_VERSION "${PROJECT_VERSION}" CACHE STRING "NMC server semantic version")
set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)
set(CMAKE_FIND_PACKAGE_NO_SYSTEM_PACKAGE_REGISTRY TRUE)
set(CMAKE_FIND_PACKAGE_NO_DEFAULT_PATH TRUE)

# Include necessary CMake modules
include(FetchContent)
include(ExternalProject) # Required for building autotools-based projects like libyaml

# --- Fetch nlohmann/json ---
FetchContent_Declare(
        nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG        v3.12.0
        # Force a modern policy context for the subproject if its CMakeLists.txt is older
        CMAKE_ARGS     -DCMAKE_POLICY_VERSION_MINIMUM=3.14
)
FetchContent_MakeAvailable(nlohmann_json)

# --- Build Zstandard (libzstd) using make ---
include(ExternalProject)

set(ZSTD_INSTALL_DIR "${CMAKE_BINARY_DIR}/_deps/zstd-install")
ExternalProject_Add(
        zstd_project
        GIT_REPOSITORY https://github.com/facebook/zstd.git
        GIT_TAG        v1.5.7
        PREFIX         "${CMAKE_BINARY_DIR}/_deps/zstd"
        # Zstd has its own Makefile; no configure step needed
        CONFIGURE_COMMAND ""
        BUILD_COMMAND    "${CMAKE_MAKE_PROGRAM}" -C "<SOURCE_DIR>"
        INSTALL_COMMAND  "${CMAKE_MAKE_PROGRAM}" -C "<SOURCE_DIR>" PREFIX="${ZSTD_INSTALL_DIR}" install
        STEP_TARGETS     build install
)

# Create an IMPORTED target for the static lib
add_library(zstd STATIC IMPORTED GLOBAL)
set_target_properties(zstd PROPERTIES
        IMPORTED_LOCATION "${ZSTD_INSTALL_DIR}/lib/libzstd.a"
        INTERFACE_INCLUDE_DIRECTORIES "${ZSTD_INSTALL_DIR}/include"
)
add_library(zstd::libzstd ALIAS zstd)
add_library(zstd::libzstd_shared ALIAS zstd)
add_library(zstd::libzstd_static ALIAS zstd)
add_dependencies(zstd zstd_project)
list(APPEND CMAKE_PREFIX_PATH "${ZSTD_INSTALL_DIR}")

# --- Now configure httplib to pick up our make‐built ZSTD ---
FetchContent_Declare(
        httplib
        GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
        GIT_TAG        v0.21.0
        CMAKE_ARGS
        -DCMAKE_POLICY_VERSION_MINIMUM=3.14
        -DHTTPLIB_USE_ZSTD_IF_AVAILABLE=ON
        -DHTTPLIB_REQUIRE_ZSTD=ON
        -DZSTD_ROOT=${ZSTD_INSTALL_DIR}
        -DZSTD_LIBRARY=${ZSTD_INSTALL_DIR}/lib/libzstd.a
        -DZSTD_INCLUDE_DIR=${ZSTD_INSTALL_DIR}/include
)
FetchContent_MakeAvailable(httplib)

# --- Fetch BLAKE3 (reference C implementation) ---
# Tracey signs UDP discovery announcements with keyed BLAKE3
# (tracey/src/discovery.rs); Continuum verifies them with the upstream C
# implementation instead of hand-written crypto. Only the portable sources
# are compiled: discovery datagrams are a few KiB, so SIMD dispatch would add
# assembler and per-architecture build requirements for no measurable gain.
# SOURCE_SUBDIR points at a directory without a CMakeLists.txt so that
# FetchContent only downloads the sources and does not pull in BLAKE3's own
# CMake project (CTest, install rules, assembler language).
FetchContent_Declare(
        blake3
        GIT_REPOSITORY https://github.com/BLAKE3-team/BLAKE3.git
        GIT_TAG        1.8.3
        SOURCE_SUBDIR  nmc-sources-only
)
FetchContent_MakeAvailable(blake3)
add_library(nmc_blake3 STATIC
        ${blake3_SOURCE_DIR}/c/blake3.c
        ${blake3_SOURCE_DIR}/c/blake3_dispatch.c
        ${blake3_SOURCE_DIR}/c/blake3_portable.c
)
target_include_directories(nmc_blake3 PUBLIC ${blake3_SOURCE_DIR}/c)
target_compile_definitions(nmc_blake3 PRIVATE
        BLAKE3_NO_SSE2
        BLAKE3_NO_SSE41
        BLAKE3_NO_AVX2
        BLAKE3_NO_AVX512
        BLAKE3_USE_NEON=0
)
set_target_properties(nmc_blake3 PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)

# --- Find OpenSSL (typically system-wide) ---
# httplib already depends on OpenSSL, so this should already be present.
# It's important to find OpenSSL BEFORE libwebsockets if libwebsockets's CMake
# expects it to be available via find_package.
find_package(OpenSSL REQUIRED)
find_package(PkgConfig QUIET)
find_package(PostgreSQL QUIET)

# Logger - https://github.com/gabime/spdlog
find_package(spdlog REQUIRED)

# --- Build and Install libyaml (Autotools project) ---
# This library is a prerequisite for the Kubernetes C client.
# Since libyaml at this tag is an autotools project, we use ExternalProject_Add
# to execute the bootstrap, configure, make, and make install commands.
set(LIBYAML_INSTALL_DIR "${CMAKE_BINARY_DIR}/_deps/libyaml_project-install")
file(MAKE_DIRECTORY "${LIBYAML_INSTALL_DIR}/include")
file(MAKE_DIRECTORY "${LIBYAML_INSTALL_DIR}/lib")
ExternalProject_Add(
        libyaml_project
        GIT_REPOSITORY https://github.com/yaml/libyaml.git
        GIT_TAG        "0.2.5"
        SOURCE_DIR     "${CMAKE_BINARY_DIR}/_deps/libyaml_project-src"
        BINARY_DIR     "${CMAKE_BINARY_DIR}/_deps/libyaml_project-build"
        INSTALL_DIR    "${LIBYAML_INSTALL_DIR}"
        CONFIGURE_COMMAND
        "${CMAKE_COMMAND}" -E chdir "<SOURCE_DIR>" ./bootstrap
        COMMAND "${CMAKE_COMMAND}" -E chdir "<BINARY_DIR>" "<SOURCE_DIR>/configure" --prefix=<INSTALL_DIR> --enable-shared --disable-static
        BUILD_COMMAND     "${CMAKE_COMMAND}" -E chdir "<BINARY_DIR>" "${CMAKE_MAKE_PROGRAM}"
        INSTALL_COMMAND   "${CMAKE_COMMAND}" -E chdir "<BINARY_DIR>" "${CMAKE_MAKE_PROGRAM}" install
        STEP_TARGETS configure build install
)
file(MAKE_DIRECTORY "${LIBYAML_INSTALL_DIR}/lib/cmake/yaml")
file(WRITE "${LIBYAML_INSTALL_DIR}/lib/cmake/yaml/yamlConfig.cmake"
        "set(YAML_FOUND TRUE)\n"
        "set(YAML_INCLUDE_DIRS \"${LIBYAML_INSTALL_DIR}/include\")\n"
        "set(YAML_LIBRARIES \"${LIBYAML_INSTALL_DIR}/lib/libyaml.so\")\n"
        "message(STATUS \"Found YAML (via custom config) in ${LIBYAML_INSTALL_DIR}/include\")\n"
)
message(STATUS "Generated dummy yamlConfig.cmake at: ${LIBYAML_INSTALL_DIR}/lib/cmake/yaml/yamlConfig.cmake")
message(STATUS "LibYAML installed to: ${LIBYAML_INSTALL_DIR}")

add_library(yaml INTERFACE IMPORTED)
set_target_properties(yaml PROPERTIES
        INTERFACE_LINK_LIBRARIES "${LIBYAML_INSTALL_DIR}/lib/libyaml.so"
        INTERFACE_INCLUDE_DIRECTORIES "${LIBYAML_INSTALL_DIR}/include"
)
add_dependencies(yaml libyaml_project)
list(APPEND CMAKE_PREFIX_PATH "${LIBYAML_INSTALL_DIR}")

# --- Find libwebsockets ---
# Kubernetes client-c expects a config package named Libwebsockets.
# deploy.sh installs libwebsockets-dev to provide this config.
set(LIBWEBSOCKETS_HINTS)
if (CMAKE_LIBRARY_ARCHITECTURE)
    list(APPEND LIBWEBSOCKETS_HINTS "/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}/cmake/libwebsockets")
endif()
list(APPEND LIBWEBSOCKETS_HINTS
        "/usr/lib/cmake/libwebsockets"
        "/usr/local/lib/cmake/libwebsockets"
)
find_package(Libwebsockets CONFIG REQUIRED PATHS ${LIBWEBSOCKETS_HINTS})
set(LIBWEBSOCKETS_CONFIG_DIR "${Libwebsockets_DIR}")

# --- Fetch Kubernetes C Client Library ---
# This is the main client library. It depends on libyaml, libwebsockets, and OpenSSL.
# Ensure these dependencies are made available by FetchContent_MakeAvailable *before*
# this FetchContent_Declare/MakeAvailable block for the Kubernetes client.
FetchContent_Declare(
        kubernetes_client_c_ext
        GIT_REPOSITORY https://github.com/kubernetes-client/c.git
        GIT_TAG        v0.13.0
        SOURCE_SUBDIR kubernetes
        CMAKE_ARGS
        -DBUILD_SHARED_LIBS=ON
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_POLICY_VERSION_MINIMUM=3.14
        -DCMAKE_FIND_PACKAGE_NO_SYSTEM_PATHS=TRUE
        -DCMAKE_PREFIX_PATH=${LIBYAML_INSTALL_DIR};${LIBWEBSOCKETS_CONFIG_DIR}
        -Dyaml_DIR=${LIBYAML_INSTALL_DIR}/lib/cmake/yaml
        -DLibwebsockets_DIR=${LIBWEBSOCKETS_CONFIG_DIR}
        -Dlibwebsockets_DIR=${LIBWEBSOCKETS_CONFIG_DIR}
        -DYAML_FOUND=TRUE
        -DYAML_LIBRARIES=${LIBYAML_INSTALL_DIR}/lib/libyaml.so
        -DYAML_INCLUDE_DIRS=${LIBYAML_INSTALL_DIR}/include
        -DCMAKE_FIND_PACKAGE_PREFER_CONFIG=TRUE
        -Dlibwebsockets_ROOT=${LIBWEBSOCKETS_CONFIG_DIR}
)
FetchContent_MakeAvailable(kubernetes_client_c_ext)
message(STATUS "kubernetes_client_c_ext_SOURCE_DIR: ${kubernetes_client_c_ext_SOURCE_DIR}")

# Add source files based on the provided directory structure
set(NMC_SERVER_SOURCES
        src/main.cpp
        src/Core/APIRoutes.cpp
        src/Core/APIRoutes_ControlSurface.cpp
        src/Core/APIRoutes_DocsAuth.cpp
        src/Core/APIRoutes_DomainCrud.cpp
        src/Core/APIRoutes_DomainProxy.cpp
        src/Core/APIRoutes_ReleaseOperate.cpp
        src/Core/APIRoutes_GitHubActions.cpp
        src/Core/APIRoutes_ReleaseOperateExecution.cpp
        src/Core/APIRoutes_ProviderCompute.cpp
        src/Core/APIRoutes_AiLab.cpp
        src/Core/APIRoutes_Tracey.cpp
        src/Core/APIRoutes_TraceyAdaptiveAssessment.cpp
        src/Core/APIRoutes_TraceyRuntime.cpp
        src/Core/APIRoutes_HostMaintenance.cpp
        src/Core/APIRoutes_Deploy.cpp
        src/Core/DeployRuns.cpp
        src/Core/HostMaintenance.cpp
        src/Core/HostMaintenanceAdapters.cpp
        src/Core/HttpServerTuning.cpp
        src/Core/NamedFields.cpp
        src/Core/RefusedRequestLog.cpp
        src/Core/RequestBodySummary.cpp
        src/Core/RouteAccess.cpp
        src/Core/K8sHandlers.cpp
        src/Core/K8sHandlers_Recovery.cpp
        src/Core/DeviceManagement.cpp
        src/Core/K8sHandlers_VCluster_Advanced.cpp
        src/Core/K8sHandlers_VCluster_Lifecycle.cpp
        src/Core/K8sHandlers_VCluster_Monitoring.cpp
        src/Core/OIDCValidator.cpp
        src/Core/OpenStackClient.cpp
        src/Core/OpenShiftClient.cpp
        src/Core/ProxmoxClient.cpp
        src/Core/ProviderDependencyPreflight.cpp
        src/Core/ProviderCompute.cpp
        src/Core/ProviderComputeJobManager.cpp
        src/Core/ServerStateStore.cpp
        src/Core/StateFileLock.cpp
        src/Core/TraceyCVEIntel.cpp
        src/Core/TraceyStateStore.cpp
        src/Core/TraceyDiscoveryAuth.cpp
        src/Core/NetSecurity.cpp
        src/Core/VersionCheck.cpp
        src/Core/Utils.cpp
)

# Add the main executable
add_executable(nmc_server ${NMC_SERVER_SOURCES})
add_dependencies(nmc_server libyaml_project)

# Add include directories for internal modules and fetched libraries.
target_include_directories(nmc_server PRIVATE
        ${kubernetes_client_c_ext_SOURCE_DIR}
        ${kubernetes_client_c_ext_SOURCE_DIR}/api
        ${kubernetes_client_c_ext_SOURCE_DIR}/config
        ${kubernetes_client_c_ext_SOURCE_DIR}/include
        ${kubernetes_client_c_ext_SOURCE_DIR}/model
        ${kubernetes_client_c_ext_SOURCE_DIR}/src
        ${kubernetes_client_c_ext_SOURCE_DIR}/watch
        ${kubernetes_client_c_ext_SOURCE_DIR}/websocket
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/Core
        ${CMAKE_SOURCE_DIR}/src/Models
)

# Link against the interface targets provided by the fetched libraries.
target_link_libraries(nmc_server PRIVATE
        nlohmann_json::nlohmann_json
        httplib
        -Wl,--whole-archive kubernetes -Wl,--no-whole-archive
        websockets
        OpenSSL::SSL
        OpenSSL::Crypto
        spdlog::spdlog_header_only
        nmc_blake3
        yaml
        # Link against Zstandard via the imported target
        ${ZSTD_LIBRARIES}
)
if (PkgConfig_FOUND)
    pkg_check_modules(LIBPQXX QUIET IMPORTED_TARGET libpqxx)
    pkg_check_modules(LIBPQ QUIET IMPORTED_TARGET libpq)
    if (LIBPQXX_FOUND)
        target_link_libraries(nmc_server PRIVATE PkgConfig::LIBPQXX pq)
        if (LIBPQ_FOUND)
            target_link_libraries(nmc_server PRIVATE PkgConfig::LIBPQ)
        elseif (PostgreSQL_FOUND)
            target_link_libraries(nmc_server PRIVATE PostgreSQL::PostgreSQL)
        endif()
        target_compile_definitions(nmc_server PRIVATE NMC_HAS_LIBPQXX=1)
        # libpqxx's headers define pqxx::type_name variables in this program that a shared libpqxx
        # defines too. If the library can see ours, it uses them instead of its own, and both sides
        # destroy them when the process ends: glibc then aborts ("free(): double free detected")
        # and the exit code is lost.
        set(NMC_PRIVATE_SYMBOLS "${CMAKE_CURRENT_SOURCE_DIR}/private-symbols.map")
        target_link_options(nmc_server PRIVATE "LINKER:--version-script=${NMC_PRIVATE_SYMBOLS}")
        set_target_properties(nmc_server PROPERTIES LINK_DEPENDS "${NMC_PRIVATE_SYMBOLS}")
    endif()
endif()
target_compile_definitions(nmc_server PRIVATE NMC_SERVER_VERSION="${NMC_SERVER_VERSION}")
# cpp-httplib's default listen backlog is 5, so a burst of dashboard
# connections overflowed the accept queue (NMC-G01). The kernel still caps
# this at net.core.somaxconn. Every nmc_server translation unit sees the same
# value, so httplib's inline functions stay ODR-consistent.
target_compile_definitions(nmc_server PRIVATE CPPHTTPLIB_LISTEN_BACKLOG=1024)

# --- Unit tests ---
# Small, dependency-light unit tests run by scripts/preflight.sh. They compile
# the same sources as the server so a security check cannot drift from the
# code it tests.
option(NMC_SERVER_BUILD_TESTS "Build nmc_server unit tests" ON)
if (NMC_SERVER_BUILD_TESTS)
    find_package(Threads REQUIRED)
    add_executable(nmc_tracey_discovery_auth_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/tracey_discovery_auth_test.cpp
            src/Core/TraceyDiscoveryAuth.cpp
            src/Core/NetSecurity.cpp
    )
    target_link_libraries(nmc_tracey_discovery_auth_test PRIVATE nlohmann_json::nlohmann_json nmc_blake3 Threads::Threads)
    add_executable(nmc_bounded_lru_cache_test ${CMAKE_SOURCE_DIR}/../tests/unit/bounded_lru_cache_test.cpp)
    add_executable(nmc_host_maintenance_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/host_maintenance_test.cpp
            src/Core/HostMaintenance.cpp
            src/Core/HostMaintenanceAdapters.cpp
            src/Core/StateFileLock.cpp
    )
    target_link_libraries(nmc_host_maintenance_test PRIVATE nlohmann_json::nlohmann_json Threads::Threads)
    target_compile_definitions(nmc_host_maintenance_test PRIVATE
            NMC_HOST_MAINTENANCE_EXAMPLE="${CMAKE_SOURCE_DIR}/../packaging/host-maintenance.example.json")
    # Reads the route registrations from the sources, so a new route without
    # a RouteAccess rule fails the build's tests (G5).
    add_executable(nmc_route_access_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/route_access_test.cpp
            src/Core/RouteAccess.cpp
    )
    target_compile_definitions(nmc_route_access_test PRIVATE
            NMC_ROUTE_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src/Core")
    add_executable(nmc_refused_request_log_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/refused_request_log_test.cpp
            src/Core/RefusedRequestLog.cpp
    )
    target_link_libraries(nmc_refused_request_log_test PRIVATE nlohmann_json::nlohmann_json Threads::Threads)
    add_executable(nmc_request_body_summary_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/request_body_summary_test.cpp
            src/Core/RequestBodySummary.cpp
    )
    target_link_libraries(nmc_request_body_summary_test PRIVATE nlohmann_json::nlohmann_json)
    add_executable(nmc_named_fields_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/named_fields_test.cpp
            src/Core/NamedFields.cpp
    )
    target_link_libraries(nmc_named_fields_test PRIVATE nlohmann_json::nlohmann_json)
    add_executable(nmc_state_file_lock_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/state_file_lock_test.cpp
            src/Core/StateFileLock.cpp
    )
    target_link_libraries(nmc_state_file_lock_test PRIVATE Threads::Threads)
    add_executable(nmc_deploy_runs_test
            ${CMAKE_SOURCE_DIR}/../tests/unit/deploy_runs_test.cpp
            src/Core/DeployRuns.cpp
    )
    target_link_libraries(nmc_deploy_runs_test PRIVATE nlohmann_json::nlohmann_json)
    target_compile_definitions(nmc_deploy_runs_test PRIVATE
            NMC_DEPLOY_PLAYBOOKS_EXAMPLE="${CMAKE_SOURCE_DIR}/../packaging/deploy-playbooks.example.json")
    if (CMAKE_CXX_COMPILER_ID MATCHES "(GNU|Clang)")
        target_compile_options(nmc_tracey_discovery_auth_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_bounded_lru_cache_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_host_maintenance_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_route_access_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_refused_request_log_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_request_body_summary_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_named_fields_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_state_file_lock_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(nmc_deploy_runs_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endif()

# Add compiler warnings for best practices
if (CMAKE_CXX_COMPILER_ID MATCHES "(GNU|Clang)")
    add_compile_options(
            -Wall          # Enable all warnings
            -Wextra        # Enable extra warnings
            -Wpedantic     # Conformance to the C++ standard
            -Werror        # Treat warnings as errors (good for CI/CD)
    )
endif()

# Keep documentation files in the build directory current when dashboard
# assets change without requiring a fresh CMake configure step.
add_custom_target(nmc_server_docs ALL
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${CMAKE_SOURCE_DIR}/src/docs"
        "${CMAKE_CURRENT_BINARY_DIR}/docs"
        COMMENT "Copying nmc_server documentation assets")
add_dependencies(nmc_server nmc_server_docs)
