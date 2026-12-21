// ======================================================================== //
// Copyright 2022-2024 Ingo Wald                                            //
//                                                                          //
// Licensed under the Apache License, Version 2.0 (the "License");          //
// you may not use this file except in compliance with the License.         //
// You may obtain a copy of the License at                                  //
//                                                                          //
//     http://www.apache.org/licenses/LICENSE-2.0                           //
//                                                                          //
// Unless required by applicable law or agreed to in writing, software      //
// distributed under the License is distributed on an "AS IS" BASIS,        //
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. //
// See the License for the specific language governing permissions and      //
// limitations under the License.                                           //
// ======================================================================== //

/*! a hay-*stack* is a description of data-parallel data */

#pragma once

#include "hayStack/HayStack.h"

namespace hs {

  /*! scalar type of a NanoVDB grid; hayStack's own type (and not
      barney's BNTexelFormat) so that NanoVDB volumes also work in
      ANARI-only builds (HS_BARNEY=OFF), which do not have barney.h */
  typedef enum { NANOVDB_TEXEL_FORMAT_FLOAT } NanoVDBTexelFormat;

  /*! like all other things in haystack, this is designed to be able
      to store *ONE RANK'S PART* of what may - across all ranks - be a
      logically much larger volume */
  struct NanoVDBVolume {
    typedef std::shared_ptr<NanoVDBVolume> SP;

    NanoVDBVolume(vec3i dims,
                     NanoVDBTexelFormat texelFormat,
                     std::vector<uint8_t> &rawData,
                     const vec3f &gridOrigin,
                     const vec3f &gridSpacing)
      : dims(dims),
        texelFormat(texelFormat),
        rawData(std::move(rawData)),
        gridOrigin(gridOrigin),
        gridSpacing(gridSpacing)
    {}

    /*! world space bounds of the grid (from the grid's own
        transform; the backends place the grid by it, too) */
    box3f getBounds() const;
    range1f getValueRange() const;

    /*! dimensions of grid of scalars in NanoVDB */
    vec3i      dims;
    /*! the NanoVDB grid buffer (one grid, as in a .nvdb file) */
    std::vector<uint8_t> rawData;
    // ScalarType scalarType;
    const NanoVDBTexelFormat texelFormat;
    vec3f gridOrigin, gridSpacing;
  };

  inline size_t sizeOfNanoVDBTexel(NanoVDBTexelFormat type)
  {
    switch(type) {
    case NANOVDB_TEXEL_FORMAT_FLOAT:
      return sizeof(float);
    default: throw std::runtime_error("un-handled scalar type");
    };
  }
  
}
