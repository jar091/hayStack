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

#include "SceneServer.h"

#include <chrono>
#include <iostream>
#include <sstream>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sys/types.h>
#include <sys/stat.h>

namespace hs {

	static const std::string SCENE_MARK = "# braas-hpc-scene";
	static const std::string XF_MARK = "# xf ";

	// ------------------------------------------------------------------
	// files
	// ------------------------------------------------------------------

	/*! size and time of a file, "" if it cannot be read */
	static std::string fileStamp(const std::string& fileName)
	{
#ifdef _WIN32
		struct _stat64 info;
		if (_stat64(fileName.c_str(), &info) != 0) return "";
#else
		struct stat info;
		if (stat(fileName.c_str(), &info) != 0) return "";
#endif
		std::ifstream in(fileName.c_str(), std::ios::binary);
		if (!in.good()) return "";
		return std::to_string((long long)info.st_size) + "," + std::to_string((long long)info.st_mtime);
	}

	/*! The files of a data URL that are known before it is loaded. Some
		loaders do not check them: a missing one would end the server. */
	static std::vector<std::string> filesOf(const std::string& content)
	{
		if (content.find("://") == content.npos)
			return { content };
		const ResourceSpecifier url(content);
		if (url.type == "materialsTest"
			|| (url.type == "cylinders" && url.where == "sample")
			|| (url.type == "capsules" && url.where == "<test>"))
			return {};
		if (url.type == "spumesh")
			return { url.where + ".domains" };
		if (url.type == "iso-dump") {
			std::vector<std::string> files;
			for (int i = 0; i < url.numParts; i++)
				for (auto ext : { ".vertex_coords.f3", ".triangle_indices.i3", ".vertex_scalars.f1" })
					files.push_back(url.where + std::to_string(i) + ext);
			return files;
		}
		std::vector<std::string> files = { url.where };
		if (url.type == "raw" && url.get_int("channels", 1) == 4)
			for (auto ext : { ".r", ".g", ".b" })
				files.push_back(url.where + ext);
		return files;
	}

	/*! the files with their size and time; throws if one cannot be read */
	static std::string stampOf(const std::string& content)
	{
		std::string result;
		for (auto file : filesOf(content)) {
			const std::string stamp = fileStamp(file);
			if (stamp.empty())
				throw std::runtime_error("cannot read '" + file + "' (" + content + ")");
			result += "|" + stamp;
		}
		return result;
	}

	/*! '~/' of a path or data URL is the home directory (there is no shell) */
	static std::string expandHome(const std::string& arg)
	{
		const char* home = getenv("HOME");
		if (!home) return arg;
		size_t pos = arg.find("://");
		if (pos == arg.npos)
			pos = 0;
		else {
			pos += 3;
			size_t digits = pos;
			while (digits < arg.size() && isdigit((unsigned char)arg[digits])) digits++;
			if (digits < arg.size() && arg[digits] == '@') pos = digits + 1;
		}
		if (arg.compare(pos, 2, "~/") != 0) return arg;
		return arg.substr(0, pos) + home + arg.substr(pos + 1);
	}

	// ------------------------------------------------------------------
	// data
	// ------------------------------------------------------------------

	/*! Loads the data of a scene; data that the current scene has already
		is used again */
	struct SceneServer::CachingLoader : public DynamicDataLoader {
		CachingLoader(mpi::Comm& workers, const LoadedData& loaded, LoadedData& newLoaded)
			: DynamicDataLoader(workers), loaded(loaded), newLoaded(newLoaded)
		{}

		~CachingLoader()
		{
			for (auto& content : allContent)
				delete std::get<2>(content);
		}

		/*! add a data URL; stamp: the state of its files */
		void add(const std::string& content, float radius, const std::string& stamp)
		{
			const size_t begin = allContent.size();
			defaultRadius = radius;
			addContent(content);
			for (size_t i = begin; i < allContent.size(); i++) {
				std::stringstream key;
				key << content << " #" << (i - begin) << " r" << radius << " " << stamp;
				keys[std::get<2>(allContent[i])] = key.str();
			}
		}

		void loadContent(LoadableContent* content, DataRank& dataGroup, bool verbose) override
		{
			const std::string key = keys[content];
			std::shared_ptr<DataRank> data;
			LoadedData::const_iterator known = newLoaded.find(key);
			if (known != newLoaded.end())
				data = known->second;
			else if ((known = loaded.find(key)) != loaded.end()) {
				data = known->second;
				if (verbose)
					std::cout << "   ... already loaded" << std::endl;
			}
			else {
				data = std::make_shared<DataRank>();
				content->executeLoad(*data, verbose);
			}
			newLoaded[key] = data;
			dataGroup.append(*data);
		}

		std::map<LoadableContent*, std::string> keys;
		const LoadedData& loaded;
		LoadedData& newLoaded;
	};

	std::string SceneServer::modelKey(const CommandLine& cl) const
	{
		std::stringstream key;
		key.precision(9);
		key << cl.numDataGroups(world.size) << " " << cl.dpr << " " << cl.cmID << " "
			<< cl.mergeUnstructuredMeshes << " " << cl.useBackground << " " << cl.ambientRadiance << " " << cl.spp;
		key << "\nenv " << cl.envMapFileName;
		if (!cl.envMapFileName.empty())
			key << stampOf(cl.envMapFileName);
		for (auto& light : cl.dirLights)
			key << "\nlight " << light.direction << light.radiance;
		for (auto& content : cl.content)
			key << "\n" << content.first << " r" << content.second << stampOf(content.first);
		return key.str();
	}

	// ------------------------------------------------------------------
	// MPI
	// ------------------------------------------------------------------

	void SceneServer::agree(const std::string& error) const
	{
		const bool failed = world.allReduceMax(error.empty() ? 0 : 1) != 0;
		if (failed)
			throw std::runtime_error(error.empty() ? "error on another rank" : error);
	}

	std::string SceneServer::fromMaster(std::string s) const
	{
		if (world.size == 1) return s;
		size_t size = s.size();
		if (world.rank == 0) {
			world.bc_send(&size, sizeof(size));
			if (size) world.bc_send(s.data(), size);
		}
		else {
			world.bc_recv(&size, sizeof(size));
			s.resize(size);
			if (size) world.bc_recv(&s[0], size);
		}
		return s;
	}

	/*! what a function throws, "" if nothing */
	template<typename Function>
	static std::string errorOf(const Function& function)
	{
		try {
			function();
		}
		catch (const std::exception& e) {
			return *e.what() ? e.what() : "unknown error";
		}
		catch (...) {
			return "unknown error";
		}
		return "";
	}

	TransferFunction SceneServer::loadTransferFunction(const std::string& fileName) const
	{
		TransferFunction result;
		if (fileName.empty()) return result;
		// only rank 0 reads the file
		std::string values;
		const std::string error = errorOf([&]() {
			if (world.rank != 0) return;
			result.load(fileName);
			values.assign((const char*)&result.domain, sizeof(result.domain));
			values.append((const char*)&result.baseDensity, sizeof(result.baseDensity));
			values.append((const char*)result.colorMap.data(), result.colorMap.size() * sizeof(result.colorMap[0]));
		});
		agree(error);
		values = fromMaster(values);
		const char* v = values.data();
		memcpy((void*)&result.domain, v, sizeof(result.domain));
		v += sizeof(result.domain);
		memcpy(&result.baseDensity, v, sizeof(result.baseDensity));
		v += sizeof(result.baseDensity);
		result.colorMap.resize((values.data() + values.size() - v) / sizeof(result.colorMap[0]));
		memcpy((void*)result.colorMap.data(), v, result.colorMap.size() * sizeof(result.colorMap[0]));
		return result;
	}

	// ------------------------------------------------------------------
	// text of a scene
	// ------------------------------------------------------------------

	bool SceneServer::isScene(const std::string& text)
	{
		return text.compare(0, SCENE_MARK.size(), SCENE_MARK) == 0;
	}

	SceneServer::Request SceneServer::parse(const std::string& text) const
	{
		const size_t end = text.find('\n');
		std::stringstream first(text.substr(SCENE_MARK.size(), end == text.npos ? end : end - SCENE_MARK.size()));
		std::string body = end == text.npos ? "" : text.substr(end + 1);
		body.erase(body.find_last_not_of(" \t\r\n") + 1);

		std::string kind, word;
		first >> kind;
		if (kind != "haystack")
			throw std::runtime_error("it is not a scene of the HayStack Composer");
		std::map<std::string, std::string> header;
		while (first >> word) {
			const size_t pos = word.find('=');
			if (pos != word.npos)
				header[word.substr(0, pos)] = word.substr(pos + 1);
		}
		unsigned long long hash = 0xcbf29ce484222325ull;
		for (unsigned char c : body)
			hash = (hash ^ c) * 0x100000001b3ull;
		char hex[32];
		snprintf(hex, sizeof(hex), "%016llx", hash);
		if (header["size"] != std::to_string(body.size()) || header["hash"] != hex)
			throw std::runtime_error("the text is incomplete or was edited by hand (use Apply Scene)");

		Request request;
		request.reload = atoll(header["reload"].c_str());
		request.releaseFirst = header["release_first"] == "1";

		std::vector<std::string> args;
		std::stringstream lines(body);
		for (std::string line; std::getline(lines, line);) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.empty()) continue;
			if (line.compare(0, XF_MARK.size(), XF_MARK) == 0) {
				std::stringstream values(line.substr(XF_MARK.size()));
				size_t count = 0;
				values >> request.xf.domain.lower >> request.xf.domain.upper >> request.xf.baseDensity >> count;
				if (!values || count == 0 || count > (1 << 20))
					throw std::runtime_error("invalid transfer function");
				request.xf.colorMap.resize(count);
				for (auto& c : request.xf.colorMap)
					values >> c.x >> c.y >> c.z >> c.w;
				if (!values)
					throw std::runtime_error("invalid transfer function");
				request.hasOwnXF = true;
			}
			else if (line[0] != '#')
				args.push_back(expandHome(line));
		}
		request.commandLine.parse(args);
		return request;
	}

	// ------------------------------------------------------------------
	// scenes
	// ------------------------------------------------------------------

	SceneServer::SceneServer(mpi::Comm& world, mpi::Comm& workers, const std::vector<int>& gpuIDs,
		bool isHeadNode, const CommandLine& commandLine)
		: world(world), workers(workers), gpuIDs(gpuIDs), isHeadNode(isHeadNode), commandLine(commandLine)
	{}

	std::unique_ptr<HayMaker> SceneServer::make(const CommandLine& cl, const TransferFunction& xf, bool releaseFirst)
	{
		newLoaded.clear();
		LocalModel model;
		model.colorMapIndex = cl.cmID;
		{
			CachingLoader loader(workers, loaded, newLoaded);
			loader.sharedLights.directional = cl.dirLights;
			loader.sharedLights.envMap = cl.envMapFileName;
			// (every step is agreed on: a rank with an error must not leave the others in a collective call)
			agree(errorOf([&]() {
				for (auto& content : cl.content)
					loader.add(content.first, content.second, stampOf(content.first));
			}));
			agree(errorOf([&]() {
				if (isHeadNode) return;
				loader.loadData(model, cl.numDataGroups(world.size), cl.dpr, cl.verbose);
				if (cl.mergeUnstructuredMeshes) {
					std::cout << "merging potentially separate unstructured meshes into single mesh" << std::endl;
					model.mergeUnstructuredMeshes();
					std::cout << "done mergine umeshes..." << std::endl;
				}
				model.computeBounds();
			}));
		}

		std::vector<std::shared_ptr<void>> kept;
		if (releaseFirst && hayMaker) {
			kept = hayMaker->volumeDataFor(model);
			hayMaker.reset();
		}
		std::unique_ptr<HayMaker> made;
		agree(errorOf([&]() {
			made.reset(cl.hanari
				? HayMaker::createAnariImplementation(world, workers, cl.spp, cl.ambientRadiance,
					cl.useBackground, model, gpuIDs, cl.verbose)
				: HayMaker::createBarneyImplementation(world, workers, cl.spp, cl.ambientRadiance,
					cl.useBackground, model, gpuIDs, cl.verbose));
		}));
		if (world.rank == 0)
			std::cout << MINI_TERMINAL_CYAN << "#hs: building barney data groups" << MINI_TERMINAL_DEFAULT << std::endl;
		made->setTransferFunction(xf);
		agree(errorOf([&]() {
			if (!isHeadNode)
				made->buildSlots();
		}));
		if (fbSize.x > 0) {
			made->resize(fbSize, fbPointer);
			if (hasCamera)
				made->setCamera(camera);
			agree(errorOf([&]() { made->renderFrame(); }));
			made->resetAccumulation();
		}
		agree(HayMaker::fatalError);
		return made;
	}

	void SceneServer::use(std::unique_ptr<HayMaker> made)
	{
		hayMaker = std::move(made); // releases the previous one
		loaded = std::move(newLoaded);
		newLoaded.clear();
		bounds = hayMaker->getWorldBounds();
		if (world.rank == 0)
			std::cout << MINI_TERMINAL_CYAN << "#hs: world bounds is " << bounds << MINI_TERMINAL_DEFAULT << std::endl;
	}

	void SceneServer::begin()
	{
		std::string key;
		agree(errorOf([&]() { key = world.rank == 0 ? modelKey(commandLine) : ""; }));
		currentKey = fromMaster(key);
		xf = loadTransferFunction(commandLine.xfFileName);
		use(make(commandLine, xf, false));
		startTime = atoll(fromMaster(std::to_string((long long)time(nullptr))).c_str());
	}

	bool SceneServer::setScene(const std::string& text)
	{
		const auto start = std::chrono::steady_clock::now();
		const bool master = world.rank == 0;
		HayMaker::keepRunning = true; // a fatal error of the renderer is an error of the new scene
		HayMaker::fatalError = "";
		bool changed = false;
		std::string done;
		try {
			Request request;
			std::string key;
			agree(errorOf([&]() {
				request = parse(text);
				if (master)
					key = modelKey(request.commandLine);
			}));
			key = fromMaster(key);
			const CommandLine& cl = request.commandLine;

			if (!cl.hanari || !commandLine.hanari)
				throw std::runtime_error("the scene of the native barney backend cannot be replaced: use ANARI (-anari)");
			if (master && (cl.port != commandLine.port || cl.createHeadNode != commandLine.createHeadNode
				|| cl.forceSingleGPU != commandLine.forceSingleGPU))
				std::cout << "@scene: the port, head node or single GPU setting changed: used after the server is started again" << std::endl;

			const TransferFunction newXF = request.hasOwnXF ? request.xf : loadTransferFunction(cl.xfFileName);
			// the time of the last Reload Data; the first scene has the data as of the start of the server
			const bool reloading = reload < 0 ? request.reload > startTime : request.reload != reload;
			if (reloading || key != currentKey) {
				LoadedData known = loaded;
				if (reloading)
					loaded.clear();
				std::unique_ptr<HayMaker> made;
				const std::string error = errorOf([&]() { made = make(cl, newXF, request.releaseFirst); });
				if (!error.empty()) {
					// data that was read already is kept: the corrected scene does not read it again
					LoadedData read = std::move(newLoaded);
					newLoaded.clear();
					loaded = known;
					loaded.insert(read.begin(), read.end());
					if (!hayMaker) {
						if (master)
							std::cout << "@scene: error: " << error << "; making the previous scene again" << std::endl;
						HayMaker::fatalError = "";
						use(make(commandLine, xf, false));
						loaded.insert(read.begin(), read.end());
					}
					else
						hayMaker->makeCurrent();
					throw std::runtime_error(error);
				}
				const size_t count = newLoaded.size();
				size_t reused = 0;
				for (auto& data : newLoaded)
					if (loaded.find(data.first) != loaded.end()) reused++;
				use(std::move(made));
				done = std::to_string(reused) + " of " + std::to_string(count) + " data parts were already loaded";
				changed = true;
			}
			else if (memcmp(&newXF.domain, &xf.domain, sizeof(xf.domain)) || newXF.baseDensity != xf.baseDensity
				|| newXF.colorMap.size() != xf.colorMap.size()
				|| memcmp((const void*)newXF.colorMap.data(), (const void*)xf.colorMap.data(), xf.colorMap.size() * sizeof(xf.colorMap[0]))) {
				hayMaker->setTransferFunction(newXF);
				hayMaker->resetAccumulation();
				done = "only the transfer function changed";
				changed = true;
			}
			// (the settings of the start stay: they are compared with those of the next scene)
			const CommandLine previous = commandLine;
			commandLine = cl;
			commandLine.port = previous.port;
			commandLine.createHeadNode = previous.createHeadNode;
			commandLine.forceSingleGPU = previous.forceSingleGPU;
			xf = newXF;
			hasOwnXF = request.hasOwnXF;
			currentKey = key;
			reload = request.reload;
		}
		catch (const std::exception& e) {
			if (!hayMaker) {
				std::cerr << "@scene: error, the previous scene cannot be made again: " << e.what() << std::endl;
				throw;
			}
			// (the workers print only errors of their own)
			if (master || std::string(e.what()) != "error on another rank")
				std::cout << "@scene: error, the current scene is kept: " << e.what() << std::endl;
			changed = false;
		}
		HayMaker::keepRunning = false;
		if (changed && master) {
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			std::cout << "@scene: applied in " << seconds << " s (" << done << ")" << std::endl;
		}
		return changed;
	}

	// ------------------------------------------------------------------
	// Renderer
	// ------------------------------------------------------------------

	void SceneServer::setTransferFunction(const TransferFunction& newXF)
	{
		xf = newXF;
		hayMaker->setTransferFunction(xf);
	}

	void SceneServer::resize(const vec2i& newSize, uint32_t* hostRgba)
	{
		fbSize = newSize;
		fbPointer = hostRgba;
		hayMaker->resize(fbSize, fbPointer);
	}

	void SceneServer::setCamera(const Camera& newCamera)
	{
		camera = newCamera;
		hasCamera = true;
		hayMaker->setCamera(camera);
	}

}
