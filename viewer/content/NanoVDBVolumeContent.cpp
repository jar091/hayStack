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


#include "NanoVDBVolumeContent.h"

#include <nanovdb/NanoVDB.h>
#if __has_include(<nanovdb/io/IO.h>)
// NanoVDB >= 32.7 (e.g. the copy in barney/3rdParty/nanovdb)
# include <nanovdb/GridHandle.h>
# include <nanovdb/io/IO.h>
#else
# include <nanovdb/util/GridHandle.h>
# include <nanovdb/util/IO.h>
#endif

namespace hs {

	NanoVDBVolumeContent::NanoVDBVolumeContent(const std::string& fileName,
		int thisPartID,
		const box3i& cellRange,
		vec3i fullVolumeDims,
		NanoVDBTexelFormat texelFormat,
		int numChannels,
		size_t gridSize)
		: fileName(fileName),
		thisPartID(thisPartID),
		cellRange(cellRange),
		fullVolumeDims(fullVolumeDims),
		texelFormat(texelFormat),
		numChannels(numChannels),
		gridSize(gridSize)
	{}

	/*! nvdb://[N@]<file>[:spacing=x,y,z][:extract=lx,ly,lz,sx,sy,sz]

	  The (first) grid of the file is loaded as one volume; the
	  renderer places it by the grid's own transform (index to world
	  map). 'spacing' and 'extract' are parsed for compatibility, but
	  a NanoVDB grid is not resampled, cut, or split into parts. */
	void NanoVDBVolumeContent::create(DataLoader* loader,
		const ResourceSpecifier& dataURL)
	{
		// the meta data only (the grid is read in executeLoad)
		auto metaData = nanovdb::io::readGridMetaData(dataURL.where);
		if (metaData.empty())
			throw std::runtime_error("NanoVDBVolumeContent: no grid in '" + dataURL.where + "'");
		const auto& meta = metaData[0];
		if (loader->myRank() == 0) {
			std::cout << "NanoVDB: '" << dataURL.where << "' has " << metaData.size()
				<< " grid(s); loading grid[0] '" << meta.gridName << "'" << std::endl;
			if (metaData.size() > 1)
				std::cout << "NanoVDB: warning: only the first grid is loaded" << std::endl;
		}

		NanoVDBTexelFormat texelFormat;
		int numChannels = 1;
		switch (meta.gridType) {
		case nanovdb::GridType::Float:
			texelFormat = NANOVDB_TEXEL_FORMAT_FLOAT;
			numChannels = 1;
			break;
		default:
			throw std::runtime_error("NanoVDBVolumeContent: '" + dataURL.where
				+ "': grid type " + std::to_string((int)meta.gridType)
				+ " is not supported (only float grids)");
		}

		// dims of the grid in voxels (index space)
		auto indexDims = meta.indexBBox.dim();
		vec3i dims(indexDims[0], indexDims[1], indexDims[2]);

		std::string spacingString = dataURL.get("spacing", "");
		if (!spacingString.empty()) {
			vec3f gridSpacing;
			int n = sscanf(spacingString.c_str(), "%f,%f,%f", &gridSpacing[0], &gridSpacing[1], &gridSpacing[2]);
			if (n != 3) throw std::runtime_error("NanoVDBVolumeContent:: could not parse spacing from '" + spacingString + "'");
			if (loader->myRank() == 0)
				std::cout << "NanoVDB: note: 'spacing' is ignored, the grid's own voxel size ("
					<< meta.voxelSize[0] << "," << meta.voxelSize[1] << "," << meta.voxelSize[2]
					<< ") is used" << std::endl;
		}

		box3i initRegion = { vec3i(0), dims - 1 };
		std::string extractString = dataURL.get("extract");
		if (!extractString.empty()) {
			vec3i lower, size;
			int n = sscanf(extractString.c_str(), "%i,%i,%i,%i,%i,%i",
				&lower.x, &lower.y, &lower.z,
				&size.x, &size.y, &size.z);
			if (n != 6)
				throw std::runtime_error("NanoVDBVolumeContent:: could not parse 'extract' value from '"
					+ extractString
					+ "' (should be 'i,i,i,i,i,i' format)");
			if (loader->myRank() == 0)
				std::cout << "NanoVDB: note: 'extract' is ignored, the whole grid is loaded" << std::endl;
		}

		// a NanoVDB grid cannot be split into bricks here: load it as
		// one part (N copies of the whole grid would be rendered N times)
		if (dataURL.numParts > 1 && loader->myRank() == 0)
			std::cout << "NanoVDB: note: " << dataURL.numParts
				<< " parts requested, the grid is loaded as one part" << std::endl;

		if (loader->myRank() == 0)
			std::cout << "NanoVDB: grid of " << dims << " voxels, world bounds ("
				<< meta.worldBBox.min()[0] << "," << meta.worldBBox.min()[1] << "," << meta.worldBBox.min()[2] << ")-("
				<< meta.worldBBox.max()[0] << "," << meta.worldBBox.max()[1] << "," << meta.worldBBox.max()[2] << ")"
				<< std::endl;

		loader->addContent(new NanoVDBVolumeContent(dataURL.where, 0,
			initRegion,
			dims, texelFormat,
			numChannels,
			(size_t)meta.gridSize));
	}

	size_t NanoVDBVolumeContent::projectedSize()
	{
		// the grid buffer (sparse: much smaller than the dense volume)
		return gridSize;
	}

	void NanoVDBVolumeContent::executeLoad(DataRank& dataGroup, bool verbose)
	{
		vec3i numVoxels = (cellRange.size() + 1);
		vec3f gridOrigin(cellRange.lower);
		vec3f gridSpacing(1.0f, 1.0f, 1.0f);

		nanovdb::GridHandle<> nanogrid = nanovdb::io::readGrid<>(fileName);
		if (!nanogrid.grid<float>())
			throw std::runtime_error("NanoVDBVolumeContent: '" + fileName + "' has no float grid");
		std::cout << "Loaded NanoVDB grid[" << nanogrid.gridMetaData()->shortGridName() << "] ("
			<< nanogrid.size() << " bytes)" << std::endl;

		std::vector<uint8_t> rawData(nanogrid.size());
		memcpy(rawData.data(), nanogrid.data(), rawData.size());

		dataGroup.nanoVDBVolumes.push_back
		(std::make_shared<NanoVDBVolume>(numVoxels, texelFormat, rawData,
			gridOrigin, gridSpacing));
	}

	std::string NanoVDBVolumeContent::toString()
	{
		std::stringstream ss;
		ss << "NanoVDBVolumeContent{#" << thisPartID << ",fileName=" << fileName << ",cellRange=" << cellRange << "}";
		return ss.str();
	}


}
