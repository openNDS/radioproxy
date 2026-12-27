cmake_minimum_required(VERSION 3.13)
project(radioproxy C)

option(BUILD_DAEMON "Build the radioproxy daemon" ON)
option(BUILD_TESTS "Build the host unit tests" ON)

set(CMAKE_C_STANDARD 99)
add_compile_options(-Wall -Wextra -Werror -D_GNU_SOURCE)

# Build identity (matches apmond conventions)
if(NOT DEFINED RADIOPROXY_PACKAGE_VERSION)
	set(RADIOPROXY_PACKAGE_VERSION "")
endif()
if(RADIOPROXY_PACKAGE_VERSION STREQUAL "" AND EXISTS ${CMAKE_SOURCE_DIR}/.git)
	execute_process(COMMAND git describe --tags --always --dirty
			WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
			OUTPUT_VARIABLE RADIOPROXY_PACKAGE_VERSION
			OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
	if(RADIOPROXY_PACKAGE_VERSION STREQUAL "")
		set(RADIOPROXY_PACKAGE_VERSION "dev")
	endif()
endif()
if(NOT DEFINED RADIOPROXY_BUILD_COMMIT)
	set(RADIOPROXY_BUILD_COMMIT "")
endif()
if(RADIOPROXY_BUILD_COMMIT STREQUAL "" AND EXISTS ${CMAKE_SOURCE_DIR}/.build_commit)
	file(STRINGS ${CMAKE_SOURCE_DIR}/.build_commit RADIOPROXY_BUILD_COMMIT LIMIT_COUNT 1)
	if(RADIOPROXY_BUILD_COMMIT MATCHES "Format")
		set(RADIOPROXY_BUILD_COMMIT "")
	endif()
endif()
if(RADIOPROXY_BUILD_COMMIT STREQUAL "" AND EXISTS ${CMAKE_SOURCE_DIR}/.git)
	execute_process(COMMAND git rev-parse --short HEAD
			WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
			OUTPUT_VARIABLE RADIOPROXY_BUILD_COMMIT
			OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif()
if(RADIOPROXY_BUILD_COMMIT STREQUAL "")
	set(RADIOPROXY_BUILD_COMMIT "unknown")
endif()
message(STATUS "radioproxy build ${RADIOPROXY_PACKAGE_VERSION} ${RADIOPROXY_BUILD_COMMIT}")

# Auto-detect OpenWrt libraries (libubox, libubus, libuci, libblobmsg_json)
find_library(UBOX_LIB ubox)
find_library(UBUS_LIB ubus)
find_library(UCI_LIB uci)
find_library(BLOBMSG_JSON_LIB blobmsg_json)
if(UBOX_LIB AND UBUS_LIB AND UCI_LIB AND BLOBMSG_JSON_LIB)
	set(HAVE_OPENWRT ON)
	message(STATUS "radioproxy: OpenWrt libraries found (uloop/ubus/uci enabled)")
else()
	set(HAVE_OPENWRT OFF)
	message(STATUS "radioproxy: building standalone host mode (epoll/UCI-file fallback)")
endif()

add_library(radioproxy_core STATIC
	src/radioproxy/ring.c
	src/radioproxy/icy.c
	src/radioproxy/decode_mp3.c
	src/radioproxy/parent.c
	src/radioproxy/config.c
	src/radioproxy/status.c
	src/radioproxy/log.c
	src/radioproxy/uci_ops.c
)
target_include_directories(radioproxy_core PUBLIC src/radioproxy)
target_compile_definitions(radioproxy_core PUBLIC
	RADIOPROXY_PACKAGE_VERSION="${RADIOPROXY_PACKAGE_VERSION}"
	RADIOPROXY_BUILD_COMMIT="${RADIOPROXY_BUILD_COMMIT}")
if(HAVE_OPENWRT)
	target_compile_definitions(radioproxy_core PUBLIC HAVE_OPENWRT=1)
	target_link_libraries(radioproxy_core PUBLIC ${UCI_LIB})
endif()
target_link_libraries(radioproxy_core PUBLIC pthread m)

if(BUILD_DAEMON)
	add_executable(radioproxy
		src/radioproxy/main.c
		src/radioproxy/http.c
		src/radioproxy/stream_client.c
		src/radioproxy/upstream.c
		src/radioproxy/ubus.c
		src/radioproxy/cli.c
	)
	target_link_libraries(radioproxy PRIVATE radioproxy_core microhttpd curl pthread m)
	if(HAVE_OPENWRT)
		target_link_libraries(radioproxy PRIVATE ${UBOX_LIB} ${UBUS_LIB} ${UCI_LIB} ${BLOBMSG_JSON_LIB})
	endif()
	install(TARGETS radioproxy RUNTIME DESTINATION sbin)
endif()

if(BUILD_TESTS)
	enable_testing()
	add_executable(test_radioproxy tests/test_radioproxy.c)
	target_link_libraries(test_radioproxy PRIVATE radioproxy_core)
	add_test(NAME unit_tests COMMAND test_radioproxy)
endif()
