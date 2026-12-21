# ======================================================================== #
# Copyright 2023-2025 Ingo Wald                                            #
#                                                                          #
# Licensed under the Apache License, Version 2.0 (the "License");          #
# you may not use this file except in compliance with the License.         #
# You may obtain a copy of the License at                                  #
#                                                                          #
#     http://www.apache.org/licenses/LICENSE-2.0                           #
#                                                                          #
# Unless required by applicable law or agreed to in writing, software      #
# distributed under the License is distributed on an "AS IS" BASIS,        #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. #
# See the License for the specific language governing permissions and      #
# limitations under the License.                                           #
# ======================================================================== #

cmake_policy(SET CMP0048 NEW)

cmake_minimum_required(VERSION 3.16)
project(HayStack VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_CUDA_USE_STATIC_CUDA_RUNTIME ON)

if(${CMAKE_VERSION} VERSION_GREATER_EQUAL 3.18)
  cmake_policy(SET CMP0104 NEW)
endif()

option(HS_MPI    "Enable MPI support in haystack" OFF)
option(HS_ANARI  "Enable ANARI Backend" ON)
option(HS_BARNEY "Enable Barney Native Backend" ON)
  
if (APPLE)
  set(HS_HAVE_CUDA OFF)
else()
  option(HS_HAVE_CUDA "Have CUDA?" ON)
endif()

if (WIN32)
  option(HS_CUTEE "Use QT Viewer and XFEditor" OFF)
else()
  option(HS_CUTEE "Use QT Viewer and XFEditor" ON)
endif()
option(HS_USE_IMGUI "Use Imgui in Non-QT viewer?" OFF)
option(HS_VIEWER "Build hsViewer" ON)

if (HS_HAVE_CUDA)
set(CMAKE_CUDA_ARCHITECTURES native)
find_package(CUDAToolkit)
enable_language(CUDA)
endif()

option(WITH_CLIENT_GPUJPEG "Enable GPUJPEG" OFF)
option(BLENDER_ADDON "Enable build HayStack Addon for Blender" OFF)

option(HS_BLENDER "Use Blender viewer?" OFF)

if(WITH_CLIENT_GPUJPEG)
	set(GPUJPEG_INCLUDE_DIR "" CACHE PATH "")
  set(GPUJPEG_LIBRARIES "" CACHE FILEPATH "")
endif()

if (WIN32)
  # the OPAQUE macro of wingdi.h breaks an enum in miniScene/Scene.h
  add_compile_definitions(NOGDI NOMINMAX)
endif()

# ------------------------------------------------------------------
# owl - do this first so miniScene can pick it up
# ------------------------------------------------------------------
if (NOT (TARGET miniScene))
  add_subdirectory(submodules/miniScene    EXCLUDE_FROM_ALL)
endif()

if (NOT (TARGET tinyAMR))
  add_subdirectory(submodules/tinyAMR      EXCLUDE_FROM_ALL)
endif()

#if (HS_HAVE_CUDA)
#  add_subdirectory(../barney/submodules/owl builddir_owl   EXCLUDE_FROM_ALL)
#endif()

if (NOT (TARGET umesh))
  add_subdirectory(submodules/umesh        EXCLUDE_FROM_ALL)
endif()
if (HS_CUTEE)
  add_subdirectory(submodules/cuteeOWL     EXCLUDE_FROM_ALL)
endif()

# ------------------------------------------------------------------
# NanoVDB (header only) for nvdb:// volumes. The headers are searched
# in the NanoVDB copy of barney next to hayStack (the same NanoVDB
# version as the renderer), in submodules/openvdb, and in the system;
# or set HS_NANOVDB_INCLUDE_DIR (directory containing nanovdb/NanoVDB.h)
# ------------------------------------------------------------------
option(HS_NANOVDB "Enable NanoVDB volumes (nvdb://)" ON)
set(HS_HAVE_NANOVDB OFF)
if (HS_NANOVDB)
  find_path(HS_NANOVDB_INCLUDE_DIR nanovdb/NanoVDB.h
    PATHS
    ${PROJECT_SOURCE_DIR}/../barney/3rdParty/nanovdb/include
    ${PROJECT_SOURCE_DIR}/submodules/openvdb/nanovdb
    NO_DEFAULT_PATH)
  find_path(HS_NANOVDB_INCLUDE_DIR nanovdb/NanoVDB.h)
  if (HS_NANOVDB_INCLUDE_DIR)
    message(STATUS "hayStack: NanoVDB headers in ${HS_NANOVDB_INCLUDE_DIR}")
    set(HS_HAVE_NANOVDB ON)
  else()
    message(WARNING "hayStack: NanoVDB headers (nanovdb/NanoVDB.h) not found - "
      "building without nvdb:// support; set HS_NANOVDB_INCLUDE_DIR")
  endif()
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

add_subdirectory(hayStack)
add_subdirectory(3rdParty/tsd_tinyexr      EXCLUDE_FROM_ALL)
add_subdirectory(viewer)
add_subdirectory(tools)

