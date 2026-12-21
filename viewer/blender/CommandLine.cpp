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

#include "CommandLine.h"

#include <iostream>
#include <stdexcept>

namespace hs {

	void usage(const std::string& error)
	{
		std::cout << "./hs{Offline,Viewer,ViewerQT} ... <args>" << std::endl;
		std::cout << "w/ args:" << std::endl;
		std::cout << "-xf file.xf   ; specify transfer function" << std::endl;
		if (!error.empty())
			throw std::runtime_error("fatal error: " + error);
		exit(0);
	}

	void CommandLine::parse(const std::vector<std::string>& args)
	{
		size_t i = 0;
		auto next = [&]() -> const std::string& {
			if (i + 1 >= args.size())
				throw std::runtime_error("cmd-line argument '" + args.back() + "' is incomplete");
			return args[++i];
		};
		auto nextInt = [&]() {
			const std::string option = args[i], value = next();
			try { return std::stoi(value); }
			catch (const std::exception&) { throw std::runtime_error("invalid value '" + value + "' of '" + option + "'"); }
		};
		auto nextFloat = [&]() {
			const std::string option = args[i], value = next();
			try { return std::stof(value); }
			catch (const std::exception&) { throw std::runtime_error("invalid value '" + value + "' of '" + option + "'"); }
		};
		auto next3f = [&]() {
			float x = nextFloat();
			float y = nextFloat();
			float z = nextFloat();
			return vec3f(x, y, z);
		};

		for (; i < args.size(); i++) {
			const std::string arg = args[i];
			if (arg.empty())
				throw std::runtime_error("empty cmd-line argument");
			if (arg[0] != '-') {
				content.push_back({ arg, defaultRadius });
			}
			else if (arg == "--no-bg") {
				bgColor = vec4f(0.f);
			}
			else if (arg == "-bg") {
				bgColor = vec4f(NAN);
			}
			else if (arg == "--bg-color") {
				bgColor.x = nextFloat();
				bgColor.y = nextFloat();
				bgColor.z = nextFloat();
				bgColor.w = nextFloat();
			}
			else if (arg == "-dp" || arg == "--data-parallel") {
				dpMode = DPMODE_DATA_PARALLEL;
			}
			else if (arg == "-sg" || arg == "--single-gpu") {
				forceSingleGPU = true;
			}
			else if (arg == "-dp1" || arg == "-dpsg" || arg == "--data-parallel-single-gpu") {
				dpMode = DPMODE_DATA_PARALLEL;
				forceSingleGPU = true;
			}
			else if (arg == "-dr" || arg == "--data-replicated") {
				dpMode = DPMODE_DATA_REPLICATED;
			}
			else if (arg == "-cm" || arg == "--color-map") {
				cmID = nextInt();
			}
			else if (arg == "-env" || arg == "--env-map") {
				envMapFileName = next();
			}
			else if (arg == "--num-frames") {
				numFramesAccum = nextInt();
			}
			else if (arg == "--ambient") {
				ambientRadiance = nextFloat();
			}
			else if (arg == "-spp" || arg == "-ppp" || arg == "--paths-per-pixel") {
				spp = nextInt();
			}
			else if (arg == "-mum" || arg == "--merge-unstructured-meshes" || arg == "--merge-umeshes") {
				mergeUnstructuredMeshes = true;
			}
			else if (arg == "--no-mum") {
				mergeUnstructuredMeshes = false;
			}
			else if (arg == "--default-radius") {
				defaultRadius = nextFloat();
			}
			else if (arg == "--measure") {
				measure = true;
			}
			else if (arg == "-o") {
				outFileName = next();
			}
			else if (arg == "--dir-light") {
				mini::DirLight light;
				light.direction = next3f();
				light.radiance = next3f();
				dirLights.push_back(light);
			}
			else if (arg == "--camera-pdu") {
				camera.vp = next3f();
				camera.vi = camera.vp + next3f();
				camera.vu = next3f();
			}
			else if (arg == "--camera") {
				camera.vp = next3f();
				camera.vi = next3f();
				camera.vu = next3f();
			}
			else if (arg == "-fovy") {
				camera.fovy = nextFloat();
			}
			else if (arg == "-xf") {
				xfFileName = next();
			}
			else if (arg == "-res" || arg == "-os" || arg == "--output-size") {
				fbSize.x = nextInt();
				fbSize.y = nextInt();
			}
			else if (arg == "-ndg") {
				ndg = nextInt();
				dpMode
					= (ndg == 1)
					? DPMODE_DATA_REPLICATED
					: DPMODE_DATA_PARALLEL;
			}
			else if (arg == "-dpr") {
				dpr = nextInt();
			}
			else if (arg == "-nhn" || arg == "--no-head-node") {
				createHeadNode = false;
			}
			else if (arg == "-hn" || arg == "-chn" ||
				arg == "--head-node" || arg == "--create-head-node") {
				createHeadNode = true;
			}
			else if (arg == "-anari" || arg == "--hanari") {
				hanari = true;
			}
			else if (arg == "-native" || arg == "--native") {
				hanari = false;
			}
			else if (arg == "-port") {
				port = nextInt();
			}
			else {
				throw std::runtime_error("unknown cmd-line argument '" + arg + "'");
			}
		}
	}

	int CommandLine::numDataGroups(int numRanks) const
	{
		if (numRanks > 1 && dpMode == DPMODE_NOT_SPECIFIED)
			throw std::runtime_error("you're running haystack in MPI mode, and with more than one rank, but didn't specify num data groups (-ndg <n>), or whether you want to run data parallel (-dp|--data-parallel) or data replicated (-dr|--data-replicated). Just to make sure we're not actually running the wrong mode I'll hereby bail out ...");
		if (ndg != 0)
			return ndg;
		// we _are_ run in mpi mode with more than one rank, and in data
		// _parallel_mode. if not otherwise specified, use one data
		// group per rank
		return dpMode == DPMODE_DATA_PARALLEL ? numRanks : 1;
	}

}
