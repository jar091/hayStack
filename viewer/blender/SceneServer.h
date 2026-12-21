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

/*! the scene of hsBlender, which can be replaced while the server runs:
    the client (Blender) sends the options and data URLs of a new scene,
    the server makes it next to the current one and uses it when it works */

#pragma once

#include "CommandLine.h"
#include "hayStack/HayMaker.h"
#include "viewer/DataLoader.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace hs {

	/*! Renders the current scene and replaces it (setScene()). All ranks
		have one and run the same calls: the master through MPIRenderer, the
		workers in MPIRenderer::runWorker().

		Text of a scene (made by the HayStack Composer add-on):

		  # braas-hpc-scene haystack size=<n> hash=<fnv1a> reload=<n> release_first=<0|1>
		  # xf <lower> <upper> <base density> <n> <r g b a> ...      (optional)
		  <one cmd-line argument per line>

		size and hash are those of the text after the first line (without
		white space at the end), reload is the time of the last Reload Data. */
	struct SceneServer : public Renderer {
		SceneServer(mpi::Comm& world, mpi::Comm& workers, const std::vector<int>& gpuIDs,
			bool isHeadNode, const CommandLine& commandLine);

		/*! make the scene of the command line; throws if it cannot be made */
		void begin();

		/*! whether a text of the client is a scene */
		static bool isScene(const std::string& text);

		/*! Replace the scene. An error never ends the server: it is printed
			and the current scene stays. Returns whether the scene changed. */
		bool setScene(const std::string& text) override;

		const BoundsData& getWorldBounds() const { return bounds; }
		int numFramesAccum() const { return commandLine.numFramesAccum; }
		/*! file of the transfer function (read again with every camera
			change); "" when there is none, or when the scene has its values */
		std::string xfFileName() const { return hasOwnXF ? "" : commandLine.xfFileName; }

		void setTransferFunction(const TransferFunction& xf) override;
		void renderFrame() override { hayMaker->renderFrame(); }
		void resize(const vec2i& fbSize, uint32_t* hostRgba) override;
		void resetAccumulation() override { hayMaker->resetAccumulation(); }
		void setCamera(const Camera& camera) override;
		void screenShot() override { hayMaker->screenShot(); }
		void terminate() override { hayMaker->terminate(); }

	private:
		/*! loaded data of a data URL (of one of its parts), by its key */
		typedef std::map<std::string, std::shared_ptr<DataRank>> LoadedData;
		struct CachingLoader;

		/*! what the text of a scene says */
		struct Request {
			CommandLine commandLine;
			TransferFunction xf;
			bool hasOwnXF = false;
			long long reload = 0;
			bool releaseFirst = false;
		};
		Request parse(const std::string& text) const;

		/*! make the scene and render it once (if there is a frame buffer);
			throws on all ranks if it fails on one. releaseFirst: release the
			current scene when the data is loaded, before the new one is made */
		std::unique_ptr<HayMaker> make(const CommandLine& commandLine, const TransferFunction& xf, bool releaseFirst);
		/*! use a scene that was made */
		void use(std::unique_ptr<HayMaker> made);
		/*! throw on all ranks if there is an error on one */
		void agree(const std::string& error) const;
		/*! the string of rank 0, on all ranks */
		std::string fromMaster(std::string s) const;
		/*! the transfer function file, on all ranks */
		TransferFunction loadTransferFunction(const std::string& fileName) const;
		/*! what the data and settings are; a scene with the same key only
			needs another transfer function */
		std::string modelKey(const CommandLine& commandLine) const;

		mpi::Comm& world;
		mpi::Comm& workers;
		const std::vector<int> gpuIDs;
		const bool isHeadNode;

		CommandLine      commandLine;
		TransferFunction xf;
		bool             hasOwnXF = false;
		std::string      currentKey;
		long long        reload = -1;   // of the last text; -1: there was none
		long long        startTime = 0;

		std::unique_ptr<HayMaker> hayMaker;
		BoundsData       bounds;
		LoadedData       loaded;    // of the current scene
		LoadedData       newLoaded; // of the scene that is being made

		// state of the view, for the next scene
		vec2i     fbSize = { 0,0 };
		uint32_t* fbPointer = nullptr;
		Camera    camera;
		bool      hasCamera = false;
	};

}
