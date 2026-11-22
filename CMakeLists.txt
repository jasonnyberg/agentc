cmake_minimum_required(VERSION 3.10)
project(AgentC VERSION 0.1.0 LANGUAGES CXX C)

# Set C++ standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Add compiler flags
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra")

include(GNUInstallDirs)

# Installed binaries/libraries locate sibling libraries relative to themselves,
# so the package also works under a non-system prefix.
set(CMAKE_INSTALL_RPATH "\$ORIGIN/../${CMAKE_INSTALL_LIBDIR};\$ORIGIN")

# AGENTC_INSTALL: installable-platform mode. When ON, install() rules for the
# public native libraries/headers (reflect, listree, cartographer, kanren,
# agentc_treesitter, libedict) are registered so `cmake --install` / CPack RPM
# can produce a package downstream consumers (DeltaGUI, brokerage-provider)
# build against instead of a source checkout. Off by default so plain
# in-tree development builds are unaffected.
option(AGENTC_INSTALL "Register install() rules for the public AgentC platform surface" ON)

include(FetchContent)
# M11: Pin GoogleTest to v1.14.0 with a content hash for reproducible builds.
# Previously fetched from the floating `main` branch (non-reproducible, offline-unsafe).
# SHA256 verified against the official GitHub release tarball.
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz
  URL_HASH SHA256=8ad598c73ad796e0d8280b082cebd82a630d73e73cd3c70057938a6501bba5d7
)
# For Windows: Prevent overriding the parent project's compiler/linker settings
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
# GoogleTest is a test-only dependency; never install it as part of the
# agentc platform package (it ships its own install() rules by default).
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

enable_testing()

# Add listree subdirectory first so it's built before reflect
add_subdirectory(listree)

# Source files for the core library (arena allocator, containers, cursor, debug)
set(REFLECT_SOURCES
    core/alloc.cpp
    core/cursor.cpp
    core/debug.cpp
    core/root1_resource_broker.cpp
)

# Create the library
add_library(reflect SHARED ${REFLECT_SOURCES})

# Expose core/ as an include path so consumers can use "core/alloc.h" etc.
target_include_directories(reflect
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# Link against listree
target_link_libraries(reflect
    PUBLIC
    listree
)

if(AGENTC_INSTALL)
    install(TARGETS reflect
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    install(DIRECTORY core/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/agentc/core
        FILES_MATCHING PATTERN "*.h"
    )
endif()


# Add tests
add_subdirectory(tests)

# Add demos
add_subdirectory(demo)

# Add J3 Interpreter (experimental VM)
# add_subdirectory(interpreter)

# Add Cartographer (Header Mapping)
add_subdirectory(cartographer)

# Add importable helper libraries / early stdlib extensions
add_subdirectory(extensions)

# Add Edict interpreter
add_subdirectory(edict)

# Add Mini-Kanren
add_subdirectory(kanren)

# Add C++ Agent (G063)
add_subdirectory(cpp-agent)

# Add Tree-Sitter integration (G094)
add_subdirectory(treesitter)

if(AGENTC_INSTALL)
    # pkg-config file so downstream projects (DeltaGUI, brokerage-provider) can
    # `pkg-config --cflags --libs agentc` instead of hardcoding paths.
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/agentc.pc.in
        ${CMAKE_CURRENT_BINARY_DIR}/agentc.pc
        @ONLY
    )
    # The single user-facing entry point: `agentc` launches an edict kernel and
    # augments it with the installed extension/runtime libraries and modules.
    install(PROGRAMS ${CMAKE_CURRENT_SOURCE_DIR}/edict.sh
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        RENAME agentc
    )
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/agentc.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
    )

    # --- CPack: prototype Fedora/RHEL RPM packaging ---
    # `cmake --build build --target package` (or `cpack` in the build dir)
    # produces agentc-<version>-1.<arch>.rpm containing the public
    # native platform surface (headers + shared libs + edict/TCC worker
    # helper binaries) so downstream apps can install it as a system
    # package instead of building against a source checkout.
    set(CPACK_PACKAGE_NAME "agentc")
    set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
    set(CPACK_PACKAGE_VENDOR "AgentC/J3")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "AgentC/J3 native platform: Edict runtime, TCC worker sandbox, Cartographer FFI, Mini-Kanren, tree-sitter bridge")
    set(CPACK_PACKAGE_CONTACT "agentc@localhost")
    set(CPACK_RESOURCE_FILE_LICENSE "" )
    unset(CPACK_RESOURCE_FILE_LICENSE)
    set(CPACK_GENERATOR "RPM")
    set(CPACK_RPM_PACKAGE_LICENSE "Proprietary")
    set(CPACK_RPM_PACKAGE_GROUP "Development/Libraries")
    set(CPACK_RPM_PACKAGE_AUTOREQPROV "yes")
    set(CPACK_RPM_PACKAGE_REQUIRES "libtree-sitter >= 0.20, libffi")
    set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
    set(CPACK_RPM_COMPRESSION_TYPE "xz")
    include(CPack)
endif()

