# ###############################################################################
# MIT License
#
# Copyright (c) 2025 Nico Trost
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
# ###############################################################################

cmake_minimum_required(VERSION 3.22)
project(WandererCoverSDK VERSION 1.6.1 DESCRIPTION "Wanderer Cover SDK for telescope control")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(WANDERER_COVER_BUILD_TESTS "Build the test programs" ON)

# std::thread needs pthreads linked explicitly on glibc < 2.34
find_package(Threads REQUIRED)

# Find libudev package
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUDEV libudev)

if(NOT LIBUDEV_FOUND)
	message(FATAL_ERROR "libudev not found. Install it with: sudo apt-get install libudev-dev")
endif()

# SDK Library - only the C API in WandererCoverSDK.h is exported
add_library(WandererCoverSDK SHARED
	WandererCoverSDK.cpp
	WandererCoverLogging.cpp
	WandererCoverSerialPort.cpp
	WandererCoverDevice.cpp
	WandererCoverProtocol.cpp)
target_include_directories(WandererCoverSDK PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(WandererCoverSDK PRIVATE ${LIBUDEV_INCLUDE_DIRS})
target_link_libraries(WandererCoverSDK PRIVATE Threads::Threads ${LIBUDEV_LIBRARIES})
target_compile_definitions(WandererCoverSDK PRIVATE WANDERER_COVER_SDK_BUILD)
target_compile_options(WandererCoverSDK PRIVATE -Wall -Wextra)
set_target_properties(WandererCoverSDK PROPERTIES
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	VERSION ${PROJECT_VERSION}
	SOVERSION ${PROJECT_VERSION_MAJOR})

if(WANDERER_COVER_BUILD_TESTS)
	# Interactive test against real hardware
	add_executable(test_wanderer_cover test_wanderer_cover.cpp)
	target_link_libraries(test_wanderer_cover WandererCoverSDK)

	# Automatic tests against a simulated cover on a pseudo terminal. Built from
	# the SDK sources, since they register the simulated device internally.
	enable_testing()
	add_executable(test_simulated_cover
		test_simulated_cover.cpp
		WandererCoverSDK.cpp
		WandererCoverLogging.cpp
		WandererCoverSerialPort.cpp
		WandererCoverDevice.cpp
		WandererCoverProtocol.cpp)
	target_include_directories(test_simulated_cover PRIVATE ${LIBUDEV_INCLUDE_DIRS})
	target_link_libraries(test_simulated_cover PRIVATE Threads::Threads ${LIBUDEV_LIBRARIES})
	target_compile_definitions(test_simulated_cover PRIVATE WANDERER_COVER_SDK_BUILD)
	target_compile_options(test_simulated_cover PRIVATE -Wall -Wextra)
	foreach(scenario
			formats commands late_status settling stops_short already_there
			reversed reversed_short reversed_jitter config_while_moving
			disconnect_while_moving new_angle angle_limits implausible_status
			power_loss power_loss_moving scan_while_opening ids ids_moved
			port_scanned_by_others port_scanned_unwatched port_in_use
			port_locked port_replaced port_relinked port_relinked_locked marker_not_a_file
			other_device)
		add_test(NAME ${scenario} COMMAND test_simulated_cover ${scenario})
		set_tests_properties(${scenario} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
	endforeach()
endif()

# Installation
install(TARGETS WandererCoverSDK
	LIBRARY DESTINATION lib
	ARCHIVE DESTINATION lib
)
install(FILES WandererCoverSDK.h DESTINATION include)
# CPack configuration for Debian package generation
set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGE_CONTACT "Nico")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/nitr57/WandererCoverSDK")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Nico")
set(CPACK_DEBIAN_PACKAGE_DESCRIPTION_SUMMARY "SDK for controlling Wanderer Cover devices via serial communication")

# Runtime dependencies
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libudev1")

# License
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")

include(CPack)
