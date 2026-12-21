// ======================================================================== //
// Copyright 2022++ Ingo Wald                                               //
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

// (c) Milan Jaros, IT4Innovations

#include "hayStack/HayMaker.h"
#include "viewer/DataLoader.h"
#include "CommandLine.h"
#include "SceneServer.h"
#if HS_HAVE_CUDA
# include <cuda_runtime.h>
#endif

#include "renderengine_data.h"
#include "renderengine_tcp.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION 1
#define STB_IMAGE_IMPLEMENTATION 1
#include "stb/stb_image.h"
#include "stb/stb_image_write.h"

#include <iostream>
#include <fstream>

#if HS_MPI
#include <unistd.h>
#endif

namespace hs {

	double t_last_render;

	CommandLine fromCL;

	// std::string FromCL::outFileName = "hayStack.png";
	// bool FromCL::measure = 0;
	// bool FromCL::verbose = true;

	inline bool verbose() { return fromCL.verbose; }

	size_t computeHashFromString(const char* s)
	{
		size_t hash = 0;
		size_t FNV_PRIME = 0x00000100000001b3ull;
		for (int i = 0; s[i] != 0; i++)
			hash = hash * FNV_PRIME ^ s[i];
		return hash;
	}

	std::vector<int> parseCommaSeparatedListOfInts(std::string s)
	{
		std::vector<std::string> tokens;
		int last = 0;
		while (true) {
			int pos = s.find(",");
			if (pos == s.npos) {
				tokens.push_back(s);
				break;
			}
			else {
				tokens.push_back(s.substr(0, pos));
				s = s.substr(pos + 1);
			}
		}

		std::vector<int> result;
		for (auto s : tokens)
			if (s != "")
				result.push_back(std::stoi(s));
		return result;
	}

	void initAllGPUs()
	{
#if __APPLE__ || !HS_HAVE_CUDA
		// no cuda on mac / CPU build
#else
		int numGPUs = 0;
		cudaGetDeviceCount(&numGPUs);
		std::cout << "#hs: found " << numGPUs
			<< " CUDA devices... initializing each one of them"
			<< "\n(we may use only some of them, but still...) " << std::endl;
		for (int i = 0; i < numGPUs; i++) {
			cudaSetDevice(i);
			cudaFree(0);
		}
		cudaSetDevice(0);
#endif
	}

#if HS_MPI
	void determineLocalProcessID(mpi::Comm& world, int& localRank, int& localSize)
	{
# if HS_FAKE_MPI
		localRank = 0;
		localSize = 1;
# else
		world.barrier();
		std::vector<char> hostName(10000);
		gethostname(hostName.data(), hostName.size());
		size_t hash = computeHashFromString(hostName.data());
		std::vector<size_t> allHostNames(world.size);
		MPI_Allgather(&hash, sizeof(hash), MPI_BYTE,
			allHostNames.data(), sizeof(hash), MPI_BYTE,
			world.comm);
		localRank = 0;
		localSize = 0;
		for (int i = 0; i < world.size; i++) {
			if (allHostNames[i] != hash) continue;
			localSize++;
			if (i < world.rank) localRank++;
		}

		for (int i = 0; i < world.size; i++) {
			world.barrier();
			if (i != world.rank) continue;
			std::cout << "#hs(" << world.rank << "): determined local rank/size as "
				<< localRank << "/" << localSize << std::endl;
		}
#endif
	}
#endif

	int getIntFromEnv(const char* varName, int fallback)
	{
		const char* var = getenv(varName);
		if (!var) return fallback;
		return std::stoi(var);
	}

	std::string getPhysicalString(int gpuID)
	{
#if defined(__APPLE__) || !HS_HAVE_CUDA
		return "<cpu>";
#else
		cudaDeviceProp props;
		cudaError_t rc = cudaGetDeviceProperties(&props, gpuID);
		if (rc != cudaSuccess)
			throw std::runtime_error("could not query cuda Device properties");
		return "PCI:"
			+ std::to_string(props.pciDomainID) + "."
			+ std::to_string(props.pciBusID) + "."
			+ std::to_string(props.pciDeviceID);
#endif
	}

	std::vector<int> selectGPUs(mpi::Comm& world, int localRank, int localSize)
	{
		const char* hcd = getenv("HS_CUDA_DEVICES");
#if defined(__APPLE__) || !HS_HAVE_CUDA
		return { -1 };
#else
		const char* cvd = getenv("CUDA_VISIBLE_DEVICES");
		int slurm_localID = getIntFromEnv("SLURM_LOCALID", -1);
		int ompi_locad_rank = getIntFromEnv("OMPI_COMM_WORLD_LOCAL_RANK", -1);
		int numGPUs;
		cudaGetDeviceCount(&numGPUs);
		std::cout << "#hs(" << world.rank << "): selecting GPUs ... " << std::endl;
		if (fromCL.forceSingleGPU) {
			std::cout << "#hs(" << world.rank << "): user requested single GPU per rank ... " << std::endl;
			if (slurm_localID >= 0) {
				int gpuID = slurm_localID % numGPUs;
				std::cout << "#hs(" << world.rank << "): "
					<< "SLURM_LOCALID=" << slurm_localID
					<< " (mod numGPUs=" << numGPUs << ")"
					<< " -> { " << gpuID << " }"
					<< " ... (that's physical GPU " << getPhysicalString(gpuID) << ")"
					<< std::endl;
				return { gpuID };
			}
			else if (hcd) {
				std::cout << "#hs(" << world.rank << "): parsing from user-supplied list " << hcd << std::endl;
				std::vector<int> gpuIDs = parseCommaSeparatedListOfInts(hcd);
				PRINT(gpuIDs.size());
				return gpuIDs;
			}
			else
				std::cout << "#hs(" << world.rank << "): "
				<< "SLURM_LOCALID=<not set> ... not using slurm(?)" << std::endl;

			int gpuID = localRank % numGPUs;
			std::cout << "#hs(" << world.rank << "): "
				<< " setting from self-determined localrank "
				<< localRank << "/" << localSize
				<< " (mod numGPUs=" << numGPUs << ")"
				<< " -> { " << gpuID << " }"
				<< " ... (that's physical GPU " << getPhysicalString(gpuID) << ")"
				<< std::endl;
			return { gpuID };
		}
		else {
			std::cout << "#hs(" << world.rank << "): user requested *multiple* GPUs per rank ... " << std::endl;
			if (cvd && slurm_localID) {
				std::cout << "#hs(" << world.rank << "): *both* SLURM_LOCALID *and* CUDA_VISIBLE_DVIES are set ... I assume slurm has pre-selected the GPUs to use, and stored it in CUDA_VISIBLE_DEVICES -> using all GPUs reported by CUDA " << std::endl;
				std::vector<int> gpuIDs;
				for (int i = 0; i < numGPUs; i++)
					gpuIDs.push_back(i);
				return gpuIDs;
			}
			std::cout << "#hs(" << world.rank << "): assume we see the actual physical devices... "
				<< "distribute these " << numGPUs << " GPUs over " << localSize
				<< " local processes..." << std::endl;
			std::vector<int> gpuIDs;
			int gpusPerRank = std::max(1, numGPUs / localSize);
			PRINT(gpusPerRank);
			assert(gpusPerRank > 0);
			for (int i = 0; i < gpusPerRank; i++)
				gpuIDs.push_back((localRank + i * localSize) % numGPUs);
			assert(!gpuIDs.empty());
			PRINT(gpuIDs.size());
			return gpuIDs;
		}
#endif
	}
}

using namespace hs;

renderengine_data g_renderengine_data_rcv;
renderengine_data g_renderengine_data;

double fps_previous_time = 0;
int fps_frame_count = 0;

void mul_vec(mini::common::vec3f& r, const float* mat, const mini::common::vec3f& vec)
{
	const float x = vec[0];
	const float y = vec[1];

	r[0] = x * mat[0 + 4 * 0] + y * mat[1 + 4 * 0] + mat[2 + 4 * 0] * vec[2];// +mat[3 + 4 * 0];
	r[1] = x * mat[0 + 4 * 1] + y * mat[1 + 4 * 1] + mat[2 + 4 * 1] * vec[2];// +mat[3 + 4 * 1];
	r[2] = x * mat[0 + 4 * 2] + y * mat[1 + 4 * 2] + mat[2 + 4 * 2] * vec[2];// +mat[3 + 4 * 2];
}

void mul_point(mini::common::vec3f& r, const float* mat, const mini::common::vec3f& vec)
{
	const float x = vec[0];
	const float y = vec[1];

	r[0] = x * mat[0 + 4 * 0] + y * mat[1 + 4 * 0] + mat[2 + 4 * 0] * vec[2] + mat[3 + 4 * 0];
	r[1] = x * mat[0 + 4 * 1] + y * mat[1 + 4 * 1] + mat[2 + 4 * 1] * vec[2] + mat[3 + 4 * 1];
	r[2] = x * mat[0 + 4 * 2] + y * mat[1 + 4 * 2] + mat[2 + 4 * 2] * vec[2] + mat[3 + 4 * 2];
}

void display_fps(int samples, double render_time, double render_time_accu, int spp_one_step)
{
	double current_time = getCurrentTime();
	fps_frame_count++;

	if (current_time - fps_previous_time >= 3.0) {

		printf("FPS: %.2f, samples: %d, render_time: %.2f, render_time_fps: %.2f, render_time_accu: %.2f, spp_one_step: %d\n", (double)fps_frame_count / (current_time - fps_previous_time), samples, render_time, 1.0 / render_time, render_time_accu, spp_one_step);
		fps_frame_count = 0;
		fps_previous_time = getCurrentTime();
	}
}

static int runServer(int ac, char** av)
{
	/*! init ALL gpus - let's do that right away, so gpus are
		initailized before mpi even gets to run */
	hs::initAllGPUs();

	hs::mpi::init(ac, av);
#if HS_FAKE_MPI
	hs::mpi::Comm world;

#ifdef WITH_GADGET_IO_LIB
	MPI_Init(&ac, &av);
#endif

#else
	hs::mpi::Comm world(MPI_COMM_WORLD);
#endif

	world.barrier();
	if (world.rank == 0) {
		std::cout << "#hv: hsviewer starting up" << std::endl; fflush(0);
	}

	// Print GPU devices
	int device_count = 0;
	std::string dev_properties = " (";
#if HS_HAVE_CUDA
	cudaGetDeviceCount(&device_count);

	for (int i = 0; i < device_count; ++i) {
		cudaDeviceProp deviceProp;
		cudaGetDeviceProperties(&deviceProp, i);
		dev_properties += std::to_string(deviceProp.pciBusID) + std::string(":") + std::to_string(deviceProp.pciDeviceID) + std::string(",");
	}
#endif
	dev_properties += ")";

	std::cout << "#hv: rank: " << world.rank << ", GPU devices: " << device_count << dev_properties << std::endl; fflush(0);

	world.barrier();

	for (int i = 1; i < ac; i++)
		if (std::string(av[i]) == "-h" || std::string(av[i]) == "--help")
			usage();
	fromCL.parse(std::vector<std::string>(av + 1, av + ac));
	const bool hanari = fromCL.hanari;

	int localRank = 0, localSize = 1;
#if HS_MPI
	determineLocalProcessID(world, localRank, localSize);
#endif
	std::vector<int> gpuIDs;
	for (int i = 0; i < world.size; i++) {
		world.barrier();
		if (i != world.rank) continue;
		gpuIDs = selectGPUs(world, localRank, localSize);
	}
	assert(!gpuIDs.empty());
	world.barrier();

	const bool isHeadNode = fromCL.createHeadNode && (world.rank == 0);
	hs::mpi::Comm workers = world.split(!isHeadNode);

	fromCL.numDataGroups(world.size); // (throws if it is not specified, but has to be)

	TcpConnection blenderClientTcp;
	//blenderClientTcp.init_sockets_cam(fromCL.server.c_str(), fromCL.port_cam, fromCL.port_data);
	// (only rank 0 talks to the client, the others would wait for a connection of their own)
	if (world.rank == 0)
		blenderClientTcp.init_sockets_data("localhost", fromCL.port);

	// the scene; it can be replaced while the server runs
	SceneServer* sceneServer = new SceneServer(world, workers, gpuIDs, isHeadNode, fromCL);
	sceneServer->begin();

	world.barrier();

	Renderer* renderer = nullptr;
	if (world.size == 1)
		// no MPI, render direcftly
		renderer = sceneServer;
	else if (world.rank == 0)
		// we're in MPI mode, _and_ the rank that runs the viewer
		renderer = new MPIRenderer(world, sceneServer);
	else {
		// we're in MPI mode, but one of the passive workers (ie NOT running the viewer)
		MPIRenderer::runWorker(world, sceneServer);
		world.barrier();
		hs::mpi::finalize();

		exit(0);
	}

	////////////////////////////////////////////////////
	fromCL.camera.vp.x = 0;
	fromCL.camera.vp.y = 0;
	fromCL.camera.vp.z = 0;

	fromCL.camera.vi.x = 0;
	fromCL.camera.vi.y = 0;
	fromCL.camera.vi.z = -1;

	fromCL.camera.vu.x = 0;
	fromCL.camera.vu.y = 1;
	fromCL.camera.vu.z = 0;

	double render_time = 0;
	double render_time_accu = 0;
	int spp_one_step = 0;

	void* fbPointer = NULL;

	std::vector<char> pixels_buf_empty;
	std::vector<char> hsDataRenderRcv;
	int total_samples = 0;
	hs::Camera camera;

	double t2 = getCurrentTime();

	/////////

	BRaaSHPCDataState hsDataState;
	memset(&hsDataState, 0, sizeof(hsDataState));
	auto setWorldBounds = [&]() {
		const BoundsData& worldBounds = sceneServer->getWorldBounds();
		for (int i = 0; i < 3; i++) {
			hsDataState.world_bounds_spatial_lower[i] = worldBounds.spatial.lower[i];
			hsDataState.world_bounds_spatial_upper[i] = worldBounds.spatial.upper[i];
		}
		hsDataState.scalars_range[0] = worldBounds.scalars.lo;
		hsDataState.scalars_range[1] = worldBounds.scalars.hi;
	};
	setWorldBounds();

	/////////

	while (true) {
		blenderClientTcp.recv_data_data((char*)&g_renderengine_data_rcv, sizeof(renderengine_data));
		if (blenderClientTcp.is_error()) {
			throw std::runtime_error("TCP Error!");
		}

		if (g_renderengine_data_rcv.reset) {
			// if (renderer != NULL) {
			// 	delete renderer;
			// 	renderer = NULL;
			// }

			blenderClientTcp.client_close();
			blenderClientTcp.server_close();

			break;
		}

		//blenderClientTcp.recv_data_data((char*)&hsDataRenderRcv, sizeof(HsDataRender));
		//if (blenderClientTcp.is_error()) {
		//	throw std::runtime_error("TCP Error!");
		//}

		int cyclesphiDataRenderSize = 0;
		blenderClientTcp.recv_data_data((char*)&cyclesphiDataRenderSize, sizeof(int));

		if (hsDataRenderRcv.size() != cyclesphiDataRenderSize) {
			hsDataRenderRcv.resize(cyclesphiDataRenderSize);
		}

		if (hsDataRenderRcv.size() > 0) {
			blenderClientTcp.recv_data_data((char*)hsDataRenderRcv.data(), hsDataRenderRcv.size());
		}

		if (pixels_buf_empty.size() != sizeof(uint32_t) * g_renderengine_data_rcv.width * g_renderengine_data_rcv.height) {
			pixels_buf_empty.resize(sizeof(uint32_t) * g_renderengine_data_rcv.width * g_renderengine_data_rcv.height);
		}

		try {

			// cam_change
			if (/*renderer == NULL || */ memcmp(&g_renderengine_data, &g_renderengine_data_rcv, sizeof(renderengine_data))) {
				memcpy(&g_renderengine_data, &g_renderengine_data_rcv, sizeof(renderengine_data));

				if (!sceneServer->xfFileName().empty()) {
					try {
						TransferFunction xf;
						xf.load(sceneServer->xfFileName());
						renderer->setTransferFunction(xf);
					}
					catch (const std::exception& ex) {
						// (e.g. it is being written now)
						std::cerr << "#hs: " << ex.what() << ", the current one is kept" << std::endl;
					}
				}

				//Camera cam = renderer->getCamera();
				renderer->resetAccumulation();
				total_samples = 0;
				render_time = 0;
				render_time_accu = 0;
				//renderer->config.camera.dirty = true;

				if (g_renderengine_data_rcv.reset || fromCL.fbSize.x != g_renderengine_data_rcv.width || fromCL.fbSize.y != g_renderengine_data_rcv.height) {
					fromCL.fbSize.x = g_renderengine_data_rcv.width;
					fromCL.fbSize.y = g_renderengine_data_rcv.height;

#if HS_HAVE_CUDA
					cudaSetDevice(0);

					if (fbPointer)
						cudaFree(fbPointer);

					if (!hanari)
						cudaMalloc(&fbPointer, fromCL.fbSize.x * fromCL.fbSize.y * sizeof(uint32_t));
					else
						cudaMallocManaged(&fbPointer, fromCL.fbSize.x * fromCL.fbSize.y * sizeof(uint32_t));
#else
					// CPU build: the frame buffer is in host memory
					if (fbPointer)
						free(fbPointer);
					fbPointer = malloc(fromCL.fbSize.x * fromCL.fbSize.y * sizeof(uint32_t));
#endif

					renderer->resize(fromCL.fbSize, (uint32_t*)fbPointer);
				}

				//renderer->setNumPPP(g_renderengine_data_rcv.step_samples);
				if (!hanari)
					camera.fovy = g_renderengine_data_rcv.cam.lens * 180.0 / M_PI;
				else
					camera.fovy = g_renderengine_data_rcv.cam.lens;

				//TODO
				//camera.type = (hs::CameraType)g_renderengine_data_rcv.cam.view_perspective;				

				mul_point(camera.vp, g_renderengine_data_rcv.cam.transform_inverse_view_matrix, fromCL.camera.vp);
				mul_point(camera.vi, g_renderengine_data_rcv.cam.transform_inverse_view_matrix, fromCL.camera.vi);
				mul_vec(camera.vu, g_renderengine_data_rcv.cam.transform_inverse_view_matrix, fromCL.camera.vu);

				//camera.vp = fromCL.camera.vp;
				//camera.vu = fromCL.camera.vu;
				//camera.vi = fromCL.camera.vi;
				//camera.fovy = fromCL.camera.fovy;
				renderer->setCamera(camera);
			}

			// if (renderer == NULL) {
			// 	continue;
			// }

			// a new scene (the client sends its Command Script when it changes)
			const std::string clientText(hsDataRenderRcv.begin(), hsDataRenderRcv.end());
			if (SceneServer::isScene(clientText) && renderer->setScene(clientText)) {
				setWorldBounds();
				total_samples = 0;
			}

			// spp_one_step = renderer->getTotalSamples();
			// double start_render_time = getCurrentTime();				
	  /////////////////////////////////////////////////
			//renderer->renderFrame();
			double t0 = getCurrentTime();
			//renderer->renderFrame(fromCL.spp);
			for (int i = 0; i < sceneServer->numFramesAccum(); i++)
				renderer->renderFrame();
			double t1 = getCurrentTime();
			static double sum_t = 0.f;
			static double sum_w = 0.f;
			sum_t = 0.8f * sum_t + (t1 - t0);
			sum_w = 0.8f * sum_w + 1.f;
			float timePerFrame = sum_t / sum_w;
			float fps = 1.f / timePerFrame;

			if (getCurrentTime() - t2 > 2.0) {
				std::string title = "HayThere (" + prettyDouble(fps) + "fps), " + std::to_string(t0) + ", " + std::to_string(t1);
				std::cout << title << std::endl;
				t2 = getCurrentTime();
			}
			/////////////////////////////////////////////////
			total_samples++;

#if HS_HAVE_CUDA
			cudaDeviceSynchronize();

			cudaSetDevice(0);
#endif

#ifdef WITH_CLIENT_GPUJPEG     
			blenderClientTcp.send_gpujpeg((char*)fbPointer, pixels_buf_empty.data(), fromCL.fbSize.x, fromCL.fbSize.y);
#else
			char* pixels_buf = (char*)fbPointer; //renderer->getBuffer();
			//((int*)pixels_buf)[0] = total_samples; //renderer->getTotalSamples();

			blenderClientTcp.send_data_data((char*)fbPointer, pixels_buf_empty.size());
#endif
			if (blenderClientTcp.is_error()) {
				throw std::runtime_error("TCP Error!");
			}

			hsDataState.fps = fps;
			hsDataState.samples = total_samples;
			blenderClientTcp.send_data_data((char*)&hsDataState, sizeof(hsDataState));

			if (blenderClientTcp.is_error()) {
				throw std::runtime_error("TCP Error!");
			}
		}
		catch (const std::exception& ex)
		{
			std::cerr << ex.what();
			exit(-1);
		}
	}

	////////////////////////////////////////////////////  
	renderer->terminate();
	world.barrier();
	hs::mpi::finalize();

	return 0;
}

int main(int ac, char** av)
{
	try {
		return runServer(ac, av);
	}
	catch (const std::exception& ex) {
		// (without this, an error at the start ends the server without a message on some systems)
		std::cout << std::flush;
		std::cerr << "#hs: error: " << ex.what() << std::endl;
		// (not exit(): with MPI the other ranks have to be ended, too)
		std::_Exit(1);
	}
}
