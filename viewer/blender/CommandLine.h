// ======================================================================== //
// Copyright 2022-2022 Ingo Wald                                            //
// Copyright 2022-2026 IT4Innovations, VSB - Technical University of Ostrava//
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

/*! command line of hsBlender. The same options and data URLs make the
    first scene (command line) and the scenes that replace it while the
    server runs (see SceneServer) */

#pragma once

#include "hayStack/HayStack.h"
#include "hayStack/TransferFunction.h"
#include <string>
#include <vector>

namespace hs {

	typedef enum {
		DPMODE_NOT_SPECIFIED,
		DPMODE_DATA_PARALLEL,
		DPMODE_DATA_REPLICATED
	} DPMode;

	struct CommandLine {
		/*! data groups per rank. '0' means 'auto - use few as we can, as
			many as we have to fit for given number of ranks */
		int dpr = 0;
		/*! num data groups. '0' will become '1' by default, but allows us
			for specifying 'hasn't been specified', which in turn allows
			the mpi mode to set it to either '1' or '1 per rank' depending
			on choesn dpmode */
		int ndg = 0;

		bool forceSingleGPU = false;

		DPMode dpMode = DPMODE_NOT_SPECIFIED;

		/*! which color map to use for color mapping (if applicable) */
		int cmID = 0;

		bool mergeUnstructuredMeshes = false;
		/*! background color; NAN = the default gradient */
		vec4f bgColor = { NAN, NAN, NAN, NAN };
		float ambientRadiance = .6f;
		std::string xfFileName = "";
		std::string outFileName = "hayStack.png";
		vec2i fbSize = { 800,600 };
		bool createHeadNode = false;
		int  numExtraDisplayRanks = 0;
		int  numFramesAccum = 1;
		int  spp = 1;
		bool verbose = true;
		struct {
			vec3f vp = vec3f(0.f);
			vec3f vi = vec3f(0.f);
			vec3f vu = vec3f(0.f, 1.f, 0.f);
			float fovy = 60.f;
		} camera;
		bool measure = 0;
		std::string envMapFileName;

		int port = 7000;

		/*! render with ANARI (true) or with native barney */
		bool hanari = true;

		/*! radius of spheres without one, for the content given after it */
		float defaultRadius = .1f;

		/*! data to load, and the default radius that applied to it */
		std::vector<std::pair<std::string, float>> content;
		std::vector<mini::DirLight> dirLights;

		/*! parse arguments (without the name of the program); throws
			std::runtime_error for unknown and incomplete ones */
		void parse(const std::vector<std::string>& args);

		/*! number of data groups in all ranks, for this many ranks; throws
			if it has to be specified, but is not */
		int numDataGroups(int numRanks) const;
	};

	void usage(const std::string& error = "");

}
