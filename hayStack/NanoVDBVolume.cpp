// ======================================================================== //
// Copyright 2022-2023 Ingo Wald                                            //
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

#include "hayStack/NanoVDBVolume.h"
#if HS_HAVE_NANOVDB
# include <nanovdb/NanoVDB.h>
#endif

namespace hs {

#if HS_HAVE_NANOVDB

  box3f NanoVDBVolume::getBounds() const
  {
    box3f bb;
    if (texelFormat == NANOVDB_TEXEL_FORMAT_FLOAT
        && rawData.size() >= sizeof(nanovdb::NanoGrid<float>)) {
      const nanovdb::NanoGrid<float> *grid
        = (const nanovdb::NanoGrid<float> *)rawData.data();
      const auto &wb = grid->worldBBox();
      if (!wb.empty()) {
        bb.lower = vec3f((float)wb.min()[0],(float)wb.min()[1],(float)wb.min()[2]);
        bb.upper = vec3f((float)wb.max()[0],(float)wb.max()[1],(float)wb.max()[2]);
        return bb;
      }
    }
    bb.lower = gridOrigin;
    bb.upper = gridOrigin + gridSpacing * vec3f(dims);
    return bb;
  }

  range1f NanoVDBVolume::getValueRange() const
  {
    range1f range;
    switch (texelFormat) {
    case NANOVDB_TEXEL_FORMAT_FLOAT:
    {
        nanovdb::NanoGrid<float>* const grid = (nanovdb::NanoGrid<float> *)rawData.data();        
        range.extend(grid->tree().root().data()->getMin());
        range.extend(grid->tree().root().data()->getMax());
    }
    break;
    default:
      HAYSTACK_NYI();
    }
    return range;
  }
#else
  // built without the NanoVDB headers: no nvdb:// loader creates
  // NanoVDB volumes then
  box3f NanoVDBVolume::getBounds() const
  {
    box3f bb;
    bb.lower = gridOrigin;
    bb.upper = gridOrigin + gridSpacing * vec3f(dims);
    return bb;
  }

  range1f NanoVDBVolume::getValueRange() const
  {
    throw std::runtime_error("hayStack was built without NanoVDB support");
  }
#endif

}
