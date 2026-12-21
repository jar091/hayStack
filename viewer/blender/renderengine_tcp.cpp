// #####################################################################################################################
// # Copyright(C) 2011-2026 IT4Innovations National Supercomputing Center, VSB - Technical University of Ostrava
// #
// # This program is free software : you can redistribute it and/or modify
// # it under the terms of the GNU General Public License as published by
// # the Free Software Foundation, either version 3 of the License, or
// # (at your option) any later version.
// #
// # This program is distributed in the hope that it will be useful,
// # but WITHOUT ANY WARRANTY; without even the implied warranty of
// # MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
// # GNU General Public License for more details.
// #
// # You should have received a copy of the GNU General Public License
// # along with this program.  If not, see <https://www.gnu.org/licenses/>.
// #
// #####################################################################################################################

#include "renderengine_tcp.h"

#include <cassert>
#include <cstdlib>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#ifdef WITH_CLIENT_HDR_BLOCK_CODEC
#include <cuda_runtime.h>
#include <cuda_fp16.h>
#include "hdr_block_codec.h"
#endif

#ifdef WITH_CLIENT_GPUJPEG
#  include <libgpujpeg/gpujpeg_common.h>
#  include <libgpujpeg/gpujpeg_decoder.h>
#  include <libgpujpeg/gpujpeg_encoder.h>
#endif

#ifdef WITH_CLIENT_LHC
#  include <cuda_runtime.h>
#  include "half_codec.h"
#  include "display_transform.h"
#endif

// #include <omp.h>
#define DEBUG_PRINT(size) //printf("%s: %lld\n", __FUNCTION__, size);

#ifdef _WIN32
#	define CHECK_CONN_ERROR { \
	if(g_connection_error != 0) { \
		printf("ConnError(%s): %s:%d %d\n", __FUNCTION__, __FILE__, __LINE__, g_connection_error); \
		int wsaError = WSAGetLastError(); \
		printf("socket error: %d (WSAECONNRESET=%d, WSAENOTCONN=%d, WSAECONNABORTED=%d)\n", \
			wsaError, WSAECONNRESET, WSAENOTCONN, WSAECONNABORTED); \
	} \
	}
#else
#	define CHECK_CONN_ERROR { \
	if(g_connection_error != 0) \
		printf("ConnError(%s): %s:%d %d\n", __FUNCTION__, __FILE__, __LINE__, g_connection_error); \
	}
#endif

// RGB
#  define TCP_WIN_SIZE_SEND (32L * 1024L * 1024L)
#  define TCP_WIN_SIZE_RECV (32L * 1024L * 1024L)

#  define TCP_BLK_SIZE (1L * 1024L * 1024L * 1024L)
#  define TCP_MAX_SIZE (128L * 1024L * 1024L)

// Upper bound for a frame payload announced by the peer (frame header / compressed frame size).
// Sizes received over the network are never trusted: a larger value is treated as a protocol
// error instead of being used for an allocation or a receive into a fixed size buffer.
// 4 GiB is far above any viewport frame (16k x 16k half4 = 2 GiB).
#  define RENDERENGINE_MAX_PAYLOAD_SIZE ((size_t)4 * 1024 * 1024 * 1024)


#ifdef _WIN32
#  define KERNEL_SOCKET_SEND(s, buf, len) send(s, buf, (int)len, 0)
#  define KERNEL_SOCKET_RECV(s, buf, len) recv(s, buf, (int)len, 0)
#  define KERNEL_SOCKET_SEND_IGNORE_RC(s, buf, len) send(s, buf, (int)len, 0)
#  define KERNEL_SOCKET_RECV_IGNORE_RC(s, buf, len) recv(s, buf, (int)len, 0)
#else
#  define KERNEL_SOCKET_SEND(s, buf, len) write(s, buf, len); 
#  define KERNEL_SOCKET_RECV(s, buf, len) read(s, buf, len); 
#  define KERNEL_SOCKET_SEND_IGNORE_RC(s, buf, len) { auto rc = write(s, buf, len); assert(rc == len); }
#  define KERNEL_SOCKET_RECV_IGNORE_RC(s, buf, len) { auto rc = read(s, buf, len); assert(rc == len); }
#endif

#ifdef _WIN32
#define SHUT_RD_WR SD_BOTH
#define SHUT_WR_ONLY SD_SEND
#define SHUT_RD_ONLY SD_RECEIVE
#else
#define SHUT_RD_WR SHUT_RDWR
#define SHUT_WR_ONLY SHUT_WR
#define SHUT_RD_ONLY SHUT_RD
#endif


TcpConnection::TcpConnection()
{
	init_port();
}

int TcpConnection::setsock_tcp_windowsize(int inSock, int inTCPWin, int inSend)
{
#  ifdef SO_SNDBUF
	int rc;
	int newTCPWin;

	// assert( inSock >= 0 );

	if (inTCPWin > 0) {

#    ifdef TCP_WINSHIFT

		/* UNICOS requires setting the winshift explicitly */
		if (inTCPWin > 65535) {
			int winShift = 0;
			int scaledWin = inTCPWin >> 16;
			while (scaledWin > 0) {
				scaledWin >>= 1;
				winShift++;
			}

			/* set TCP window shift */
			rc = setsockopt(inSock, IPPROTO_TCP, TCP_WINSHIFT, (char*)&winShift, sizeof(winShift));
			if (rc < 0) {
				return rc;
			}

			/* Note: you cannot verify TCP window shift, since it returns
			 * a structure and not the same integer we use to set it. (ugh) */
		}
#    endif /* TCP_WINSHIFT  */

#    ifdef TCP_RFC1323
		/* On AIX, RFC 1323 extensions can be set system-wide,
		 * using the 'no' network options command. But we can also set them
		 * per-socket, so let's try just in case. */
		if (inTCPWin > 65535) {
			/* enable RFC 1323 */
			int on = 1;
			rc = setsockopt(inSock, IPPROTO_TCP, TCP_RFC1323, (char*)&on, sizeof(on));
			if (rc < 0) {
				return rc;
			}
		}
#    endif /* TCP_RFC1323 */

		if (!inSend) {
			/* receive buffer -- set
			 * note: results are verified after connect() or listen(),
			 * since some OS's don't show the corrected value until then. */
			newTCPWin = inTCPWin;
			rc = setsockopt(inSock, SOL_SOCKET, SO_RCVBUF, (char*)&newTCPWin, sizeof(newTCPWin));
		}
		else {
			/* send buffer -- set
			 * note: results are verified after connect() or listen(),
			 * since some OS's don't show the corrected value until then. */
			newTCPWin = inTCPWin;
			rc = setsockopt(inSock, SOL_SOCKET, SO_SNDBUF, (char*)&newTCPWin, sizeof(newTCPWin));
		}
		if (rc < 0) {
			return rc;
		}
	}
#  endif /* SO_SNDBUF */

	return 0;
} /* end setsock_tcp_windowsize */

bool TcpConnection::client_check()
{
	return (g_client_id_cam[g_port_offset] != -1 && g_client_id_data[g_port_offset] != -1);
	// check_socket(g_client_id_cam) || check_socket(g_client_id_data);
}

bool TcpConnection::server_check()
{
	return (g_server_id_cam[g_port_offset] != -1 && g_server_id_data[g_port_offset] != -1);
	// check_socket(g_server_id_cam) || check_socket(g_server_id_data);
}

bool TcpConnection::is_error()
{
	return g_connection_error != 0;
}

bool TcpConnection::init_wsa()
{
#  ifdef WIN32
	WSADATA wsaData;
	// Request Winsock version 2.2
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
		WSACleanup();
		return false;
	}

#  endif
	return true;
}

void TcpConnection::init_port()
{
	if (g_port_offset == -1) {
		for (int tid = 0; tid < MAX_CONNECTIONS; tid++) {
			g_server_id_cam[tid] = -1;
			g_client_id_cam[tid] = -1;
			g_server_id_data[tid] = -1;
			g_client_id_data[tid] = -1;
		}

		g_connection_error = 0;
		g_port_offset = 0;
	}
}

void TcpConnection::close_wsa()
{
#  ifdef WIN32
	WSACleanup();
#  endif
}

bool TcpConnection::server_create(int port,
	int& server_id,
	int& client_id,
	sockaddr_in& server_sock,
	sockaddr_in& client_sock,
	bool only_accept)
{
	init_port();

	if (!only_accept) {
		if (!init_wsa()) {
			return false;
		}

		int type = SOCK_STREAM;
		int protocol = IPPROTO_TCP;

		//#  ifdef WITH_SOCKET_UDP
		//		type = SOCK_DGRAM;
		//		protocol = IPPROTO_UDP;
		//#  endif

		server_id = socket(AF_INET, type, protocol);

		if (server_id == -1) {
			printf("server_id == -1\n");
			fflush(0);
			return false;
		}

#if defined(WIN32)
		int reuse = 1;
		setsockopt(server_id, SOL_SOCKET, SO_REUSEADDR,reinterpret_cast<const char*>(&reuse),sizeof(reuse));
#else
		int enable = 1;
		setsockopt(server_id, SOL_SOCKET, SO_REUSEPORT, &enable, sizeof(int));
#endif

		// timeval tv;
		// tv.tv_sec = g_timeval_sec;
		// tv.tv_usec = 0;
		// if (setsockopt(server_id, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv)) < 0) {
		//  printf("setsockopt == -1\n");
		//  fflush(0);
		//  return false;
		//}

		// sockaddr_in sock_name;
		memset(&server_sock, 0, sizeof(server_sock));
		memset(&client_sock, 0, sizeof(client_sock));
		server_sock.sin_family = AF_INET;
		server_sock.sin_port = htons(port);
		// listens on all interfaces: the client usually reaches the render node through an SSH
		// tunnel that ends on another host (login node), so loopback only would not work there.
		// The protocol has no authentication - keep the port closed to untrusted networks.
		server_sock.sin_addr.s_addr = INADDR_ANY;

		int err_bind = bind(server_id, (sockaddr*)&server_sock, sizeof(server_sock));
		if (err_bind == -1) {
			printf("err_bind == -1\n");
			fflush(0);
			return false;
		}

		//#  ifdef WITH_SOCKET_UDP
		//		client_id = server_id;
		//#  else

		int err_listen = listen(server_id, 1);
		if (err_listen == -1) {
			printf("err_listen == -1\n");
			fflush(0);
			return false;
		}
		//#    if defined(WITH_SOCKET_ONLY_DATA)
		//		return true;
		//#    endif
	}

	sockaddr_in client_info;
	socklen_t addr_len = sizeof(client_info);

	printf("listen on %d\n", port);

	client_id = accept(server_id, (sockaddr*)&client_info, &addr_len);
	if (client_id == -1) {
		printf("client_id == -1\n");
		fflush(0);
		return false;
	}
	//#  endif

		// printf("accept\n");
	printf("accept on %d <-> %d\n", port, client_info.sin_port);

	fflush(0);

	g_connection_error = 0;

	return true;
}

bool TcpConnection::client_create(const char* server_name, int port, int& client_id, sockaddr_in& client_sock)
{
	// printf("connect to %s:%d\n", server_name, port);
	init_port();

	if (!init_wsa()) {
		return false;
	}

	hostent* host = gethostbyname(server_name);
	if (host == NULL) {
		printf("host == NULL\n");
		fflush(0);
		return false;
	}

	int type = SOCK_STREAM;
	int protocol = IPPROTO_TCP;

	//#  ifdef WITH_SOCKET_UDP
	//	type = SOCK_DGRAM;
	//	protocol = IPPROTO_UDP;
	//#  endif

	client_id = socket(AF_INET, type, protocol);
	if (client_id == -1) {
		printf("client_id == -1\n");
		fflush(0);
		return false;
	}

	// timeval tv;
	// tv.tv_sec = g_timeval_sec;
	// tv.tv_usec = 0;
	// if (setsockopt(6client_id, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv)) < 0) {
	//  printf("setsockopt == -1\n");
	//  fflush(0);
	//  return false;
	//}
	// netsh int tcp set global autotuninglevel=normal

#  ifdef TCP_OPTIMIZATION
#    ifdef _WIN32
#      define SIO_TCP_SET_ACK_FREQUENCY _WSAIOW(IOC_VENDOR, 23)
	int freq = 1;
	unsigned long bytes = 0;
	int result = WSAIoctl(
		client_id, SIO_TCP_SET_ACK_FREQUENCY, &freq, sizeof(freq), NULL, 0, &bytes, NULL, NULL);
	int i = 1;
	setsockopt(client_id, IPPROTO_TCP, TCP_NODELAY, (char*)&i, sizeof(i));
#    else
	int i = 1;
	setsockopt(client_id, IPPROTO_TCP, TCP_NODELAY, (char*)&i, sizeof(i));
	i = 1;
	//setsockopt(client_id, IPPROTO_TCP, TCP_QUICKACK, (char*)&i, sizeof(i));
#    endif

#    if 1 
	setsock_tcp_windowsize(client_id, TCP_WIN_SIZE_SEND, 1);
	setsock_tcp_windowsize(client_id, TCP_WIN_SIZE_RECV, 0);
#    endif

//#ifdef _WIN32
	// Enable TCP keep-alive
	 int bOptVal = 1;
	 int bOptLen = sizeof(bOptVal);
	 setsockopt(client_id, SOL_SOCKET, SO_KEEPALIVE, (char*)&bOptVal, bOptLen);

	// Configure keep-alive parameters (optional but recommended)
//	tcp_keepalive keepalive_vals;
//	keepalive_vals.onoff = 1;
//	keepalive_vals.keepalivetime = 10000;  // 10 seconds
//	keepalive_vals.keepaliveinterval = 1000;  // 1 second
//	DWORD dwBytesRet;
//	WSAIoctl(client_id, SIO_KEEPALIVE_VALS, &keepalive_vals, sizeof(keepalive_vals),
//		NULL, 0, &dwBytesRet, NULL, NULL);
//#endif


#  endif

	// sockaddr_in client_sock;
	memset(&client_sock, 0, sizeof(client_sock));
	client_sock.sin_family = AF_INET;
	client_sock.sin_port = htons(port);
	memcpy(&(client_sock.sin_addr), host->h_addr, host->h_length);

	//#  ifndef WITH_SOCKET_UDP

	int connect_count = 0;
	g_connection_error = 0;

	while (true) {
#    ifdef _WIN32
		Sleep(2);
#    else
		usleep(2000000);
#    endif

		int err_connect = connect(client_id, (sockaddr*)&client_sock, sizeof(client_sock));
		if (client_id == -1) {
			printf("disconnect\n");
			return false;
		}

		connect_count++;

		if (connect_count < 2 && err_connect == -1) {
			printf("%d: wait on server %s:%d\n", connect_count, server_name, port);

			//#      ifdef _WIN32
			//      Sleep(2);
			//#      else
			//      usleep(2000000);
			//#      endif
			continue;
		}
		g_connection_error = err_connect;
		CHECK_CONN_ERROR;
		break;
	}
	//#  endif

		// printf("connect\n");
	printf("connect to %s:%d\n", server_name, port);
	fflush(0);

	return true;
}

void TcpConnection::close_tcp(int id)
{
	shutdown(id, SHUT_RD_WR);

#  ifdef WIN32
	closesocket(id);
#  else
	close(id);
#  endif
}

void TcpConnection::client_close()
{
	//#  if 0  // ndef _WIN32
	//#    pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
	//#  endif
	for (int tid = 0; tid < MAX_CONNECTIONS; tid++) {
		// int tid = omp_get_thread_num();
		close_tcp(g_client_id_cam[tid]);
		close_tcp(g_client_id_data[tid]);

		//g_server_id_cam[tid] = -1;
		g_client_id_cam[tid] = -1;

		//g_server_id_data[tid] = -1;
		g_client_id_data[tid] = -1;
	}

	g_connection_error = 0;
	g_port_offset = -1;

	reset_stream();
}

void TcpConnection::server_close()
{
	//#  if 0  // ndef _WIN32
	//#    pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
	//#  endif
	for (int tid = 0; tid < MAX_CONNECTIONS; tid++) {
		// int tid = omp_get_thread_num();
		close_tcp(g_server_id_cam[tid]);
		close_tcp(g_server_id_data[tid]);

		g_server_id_cam[tid] = -1;
		g_server_id_data[tid] = -1;
	}

	g_connection_error = 0;
	g_port_offset = -1;

	reset_stream();

	//close_wsa();
}

void TcpConnection::init_sockets_cam(const char* server, int port_cam, int port_data, bool is_server)
{
	g_is_server = is_server;
	init_port();

	if (g_client_id_cam[g_port_offset] == -1) {
		init_wsa();
		//#  if defined(BLENDER_CLIENT)
		if (g_is_server) {

			const char* env_p_port_cam = std::getenv("SOCKET_SERVER_PORT_CAM");
			if (port_cam == 0 && env_p_port_cam) {
				port_cam = atoi(env_p_port_cam);
			}

			if (port_cam != 0) {
				g_port_cam = port_cam;
			} 
			
			if (g_port_cam == 0) {
				printf("TcpConnection::init_sockets_cam: port_cam is not set!!!");
				return;
			}

			//#    if 0  // ndef _WIN32
			//#      pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
			//#    endif
					//for (int tid = 0; tid < SOCKET_CONNECTIONS; tid++) {
						// int tid = omp_get_thread_num();
			server_create(g_port_cam + g_port_offset,
				g_server_id_cam[g_port_offset],
				g_client_id_cam[g_port_offset],
				g_server_sockaddr_cam[g_port_offset],
				g_client_sockaddr_cam[g_port_offset], false);
			//}

	//#    ifdef WITH_SOCKET_UDP
	//		char ack = -1;
	//		recv_data_cam(&ack, sizeof(ack), false);
	//#    endif

			init_sockets_data(server, port_data);

			//#  else
		}
		else {

			const char* env_p_port_cam = std::getenv("SOCKET_SERVER_PORT_CAM");
			if (port_cam == 0 && env_p_port_cam) {
				port_cam = atoi(env_p_port_cam);
			}

			if (port_cam != 0) {
				g_port_cam = port_cam;
			}

			if (g_port_cam == 0) {
				printf("TcpConnection::init_sockets_cam: port_cam is not set!!!");
				return;
			}

			const char* env_p_name_cam = std::getenv("SOCKET_SERVER_NAME_CAM");
			if (server != NULL) {
				g_server_cam = std::string(server);
			}
			else if (env_p_name_cam != NULL) {
				g_server_cam = std::string(env_p_name_cam);
			}

			//#    if 0  // ndef _WIN32
			//#      pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
			//#    endif
					//for (int tid = 0; tid < SOCKET_CONNECTIONS; tid++) {
						// int tid = omp_get_thread_num();
			client_create(g_server_cam.c_str(), g_port_cam + g_port_offset, g_client_id_cam[g_port_offset], g_client_sockaddr_cam[g_port_offset]);
			//}

#    ifndef WITH_CLIENT_RENDERENGINE_SENDER
			init_sockets_data(server, port_data);
#    endif

			//#    ifdef WITH_SOCKET_UDP
			//		char ack = -1;
			//		send_data_cam(&ack, sizeof(ack), false);
			//#    endif

	//#  endif
		}
	}
}

void TcpConnection::init_sockets_data(const char* server, int port, bool is_server)
{
	g_is_server = is_server;
	init_port();

	if (g_client_id_data[g_port_offset] == -1) {
		init_wsa();

		// new connection -> the peer starts without any codec history
		reset_stream();

		//#  if (!defined(WITH_SOCKET_ONLY_DATA) && !defined(BLENDER_CLIENT) && \
		//       !defined(WITH_CLIENT_MPI_VRCLIENT)) || \
		//      (defined(WITH_SOCKET_ONLY_DATA) && defined(BLENDER_CLIENT))
		if (!g_is_server) {

			const char* env_p_port_data = std::getenv("SOCKET_SERVER_PORT_DATA");
			if (port == 0 && env_p_port_data) {
				// port = atoi(env_p_port_data);
				port = atoi(env_p_port_data);
			}

			if (port != 0) {
				g_port_data = port;
			}

			if (g_port_data == 0) {
				printf("TcpConnection::init_sockets_data: port_data is not set!!!");
				return;
			}

			const char* env_p_name_data = std::getenv("SOCKET_SERVER_NAME_DATA");
			//char server_temp[1024];
			//strcpy(server_temp, "localhost");

			if (server != NULL) {
				g_server_data = std::string(server);
			} else if (env_p_name_data != NULL) {
				g_server_data = std::string(env_p_name_data);
			}

			//#    ifdef WITH_SOCKET_ONLY_DATA
			//		//#ifndef _WIN32
			//		//#        pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
			//		//#endif
			//		//for (int tid = 0; tid < SOCKET_CONNECTIONS; tid++) {
			//			// int tid = i;//omp_get_thread_num();
			//			//#        pragma omp critical
			//			client_create(server_temp, port + g_port_offset, g_client_id_data[g_port_offset], g_client_sockaddr_data[g_port_offset]);
			//		//}
			//#    else
			//#      if 0  // ndef _WIN32
			//#        pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
			//#      endif
					//for (int tid = 0; tid < SOCKET_CONNECTIONS; tid++) {
						// int tid = omp_get_thread_num();
			client_create(g_server_data.c_str(), g_port_data + g_port_offset, g_client_id_data[g_port_offset], g_client_sockaddr_data[g_port_offset]);
			//}
	//#    endif
			// char ack = -1;
			// send_data_data(&ack, sizeof(ack));

	//#  else
		}
		else {

			const char* env_p_port_data = std::getenv("SOCKET_SERVER_PORT_DATA");
			if (port == 0 && env_p_port_data) {
				// port = atoi(env_p_port_data);
				port = atoi(env_p_port_data);
			}

			if (port != 0) {
				g_port_data = port;
			}

			if (g_port_data == 0) {
				printf("TcpConnection::init_sockets_data: port_data is not set!!!");
				return;
			}

			//#    if 0// defined(WITH_SOCKET_ONLY_DATA)
			//		server_create(port,
			//			g_server_id_data[0],
			//			g_client_id_data[0],
			//			g_server_sockaddr_data[0],
			//			g_client_sockaddr_data[0],
			//			false);
			//
			//		for (int tid = 1; tid < SOCKET_CONNECTIONS; tid++) {
			//			g_server_id_data[tid] = g_server_id_data[0];
			//			g_server_sockaddr_data[tid] = g_server_sockaddr_data[0];
			//		}
			//
			//		//#        pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
			//		for (int i = 0; i < SOCKET_CONNECTIONS; i++) {
			//			int tid = i;  // omp_get_thread_num();
			//			//#pragma omp critical
			//			server_create(port,
			//				g_server_id_data[tid],
			//				g_client_id_data[tid],
			//				g_server_sockaddr_data[tid],
			//				g_client_sockaddr_data[tid],
			//				true);
			//		}
			//
			//#    else
			//#      if 0  // ndef _WIN32
			//#        pragma omp parallel for num_threads(SOCKET_CONNECTIONS)
			//#      endif
					//for (int tid = 0; tid < SOCKET_CONNECTIONS; tid++) {
						// int tid = omp_get_thread_num();
			server_create(g_port_data + g_port_offset,
				g_server_id_data[g_port_offset],
				g_client_id_data[g_port_offset],
				g_server_sockaddr_data[g_port_offset],
				g_client_sockaddr_data[g_port_offset], false);
			//}
			// char ack = -1;
			// recv_data_data(&ack, sizeof(ack));
	//#    endif
	//#  endif
		}
	}
}

void TcpConnection::send_data_cam(char* data, size_t size, char ack_enabled)
{
	DEBUG_PRINT(size);

	init_sockets_cam();

	if (is_error())
		return;

	size_t sended_size = 0;

	while (sended_size != size) {
		size_t size_to_send = size - sended_size;
		if (size_to_send > TCP_MAX_SIZE) {
			size_to_send = TCP_MAX_SIZE;
		}

		int temp = KERNEL_SOCKET_SEND(g_client_id_cam[g_port_offset], (char*)data + sended_size, size_to_send);

		if (temp < 1) {
			g_connection_error = 1;
			CHECK_CONN_ERROR;
			break;
		}

		sended_size += temp;
	}

	if (ack_enabled) {
		char ack = 0;
		KERNEL_SOCKET_RECV_IGNORE_RC(g_client_id_cam[g_port_offset], &ack, 1);
		if (ack != ack_enabled) {
			printf("error in send_data_cam (ack != ack_enabled): %d != %d\n", (int)ack, (int)ack_enabled);
			g_connection_error = 1;
			CHECK_CONN_ERROR;
		}
	}
}

void TcpConnection::send_data_data(char* data, size_t size, char ack_enabled)
{
	DEBUG_PRINT(size);

	init_sockets_data();

	if (is_error())
		return;

	size_t sended_size = 0;

	while (sended_size != size) {
		size_t size_to_send = size - sended_size;
		if (size_to_send > TCP_MAX_SIZE) {
			size_to_send = TCP_MAX_SIZE;
		}

		int temp = KERNEL_SOCKET_SEND(g_client_id_data[g_port_offset], (char*)data + sended_size, size_to_send);

		if (temp < 1) {
			g_connection_error = 1;
			CHECK_CONN_ERROR;
			break;
		}

		sended_size += temp;
	}

	if (ack_enabled) {
		char ack = 0;
		KERNEL_SOCKET_RECV_IGNORE_RC(g_client_id_data[g_port_offset], &ack, 1);
		if (ack != ack_enabled) {
			printf("error in send_data_data (ack != ack_enabled): %d != %d\n", (int)ack, (int)ack_enabled);
			g_connection_error = 1;
			CHECK_CONN_ERROR;
		}
	}
}

void TcpConnection::recv_data_cam(char* data, size_t size, char ack_enabled)
{
	DEBUG_PRINT(size);

	init_sockets_cam();

	if (is_error())
		return;

	size_t sended_size = 0;

	while (sended_size != size) {
		size_t size_to_send = size - sended_size;
		if (size_to_send > TCP_MAX_SIZE) {
			size_to_send = TCP_MAX_SIZE;
		}

		int temp = KERNEL_SOCKET_RECV(g_client_id_cam[g_port_offset], (char*)data + sended_size, size_to_send);

		if (temp < 1) {
			g_connection_error = 1;
			CHECK_CONN_ERROR;
			break;
		}

		sended_size += temp;
	}

	if (ack_enabled) {
		KERNEL_SOCKET_SEND_IGNORE_RC(g_client_id_cam[g_port_offset], &ack_enabled, 1);
	}
}

void TcpConnection::recv_data_data(char* data, size_t size, char ack_enabled)
{
	DEBUG_PRINT(size);

	init_sockets_data();

	if (is_error())
		return;

	size_t sended_size = 0;

	// bytes given back by unread() come first
	if (g_unread_pos < g_unread.size()) {
		size_t n = g_unread.size() - g_unread_pos;
		if (n > size)
			n = size;
		memcpy(data, g_unread.data() + g_unread_pos, n);
		g_unread_pos += n;
		if (g_unread_pos >= g_unread.size()) {
			g_unread.clear();
			g_unread_pos = 0;
		}
		sended_size = n;
	}

	while (sended_size != size) {
		size_t size_to_send = size - sended_size;
		if (size_to_send > TCP_MAX_SIZE) {
			size_to_send = TCP_MAX_SIZE;
		}

		int temp = KERNEL_SOCKET_RECV(g_client_id_data[g_port_offset], (char*)data + sended_size, size_to_send);

		if (temp < 1) {
			g_connection_error = 1;
			CHECK_CONN_ERROR;
			break;
		}

		sended_size += temp;
	}

	if (ack_enabled) {
		KERNEL_SOCKET_SEND_IGNORE_RC(g_client_id_data[g_port_offset], &ack_enabled, 1);
	}
}

// limit UDP 65,507 bytes

void TcpConnection::send_data(char* data, size_t size)
{
	send_data_data(data, size);
}

void TcpConnection::recv_data(char* data, size_t size)
{
	recv_data_data(data, size);
}

void TcpConnection::close_kernelglobal()
{
	client_close();
}

void TcpConnection::write_data_kernelglobal(void* data, size_t size)
{
	send_data_data((char*)data, size);
}

bool TcpConnection::read_data_kernelglobal(void* data, size_t size)
{
	recv_data_cam((char*)data, size);

	return true;
}

void TcpConnection::rgb_to_yuv_i420(unsigned char* destination, unsigned char* source, int tile_h, int tile_w)
{
	unsigned char* dst_y = destination;
	unsigned char* dst_u = destination + tile_w * tile_h;
	unsigned char* dst_v = destination + tile_w * tile_h + tile_w * tile_h / 4;

#pragma omp parallel for
	for (int y = 0; y < tile_h; y++) {
		for (int x = 0; x < tile_w; x++) {

			int index_src = x + y * tile_w;

			// if (x >= tile_w) {
			//    index_src += tile_h * tile_w;
			//}

			unsigned char r = source[index_src * 4 + 0];
			unsigned char g = source[index_src * 4 + 1];
			unsigned char b = source[index_src * 4 + 2];

			// Y
			int index_y = x + y * tile_w;
			dst_y[index_y] = ((66 * r + 129 * g + 25 * b) >> 8) + 16;

			// U
			if (x % 2 == 0 && y % 2 == 0) {
				int index_u = (x / 2) + (y / 2) * (tile_w / 2);
				dst_u[index_u] = ((-38 * r + -74 * g + 112 * b) >> 8) + 128;
			}

			// V
			if (x % 2 == 0 && y % 2 == 0) {
				int index_v = (x / 2) + (y / 2) * (tile_w / 2);
				dst_v[index_v] = ((112 * r + -94 * g + -18 * b) >> 8) + 128;
			}
		}
	}
}

#if 0  // def WITH_CLIENT_GPUJPEG
void TcpConnection::rgb_to_half(
	unsigned short* destination, unsigned char* source, int tile_h, int tile_w)
{
#  pragma omp parallel for
	for (int y = 0; y < tile_h; y++) {
		for (int x = 0; x < tile_w; x++) {

			int index_src = x + y * tile_w;
			int index_dst = x + y * tile_w;

			float scale = 1.0f / 255.0f;
			unsigned short* h = &destination[index_dst * 4 + 0];
			unsigned char* f = &source[index_src * 3 + 0];

			for (int i = 0; i < 4; i++) {
				/* optimized float to half for pixels:
				 * assumes no negative, no nan, no inf, and sets denormal to 0 */
				union {
					unsigned int i;
					float f;
				} in;
				float fscale = ((i == 3) ? 255.0f : f[i]) * scale;
				in.f = (fscale > 0.0f) ? ((fscale < 65504.0f) ? fscale : 65504.0f) : 0.0f;
				int x = in.i;

				int absolute = x & 0x7FFFFFFF;
				int Z = absolute + 0xC8000000;
				int result = (absolute < 0x38800000) ? 0 : Z;
				int rshift = (result >> 13);

				h[i] = (rshift & 0x7FFF);
			}
		}
	}
}

#else
void TcpConnection::rgb_to_half(unsigned short* destination, unsigned char* source, int tile_h, int tile_w)
{
#  pragma omp parallel for
	for (int y = 0; y < tile_h; y++) {
		for (int x = 0; x < tile_w; x++) {

			int index_src = x + y * tile_w;
			int index_dst = x + y * tile_w;

			float scale = 1.0f / 255.0f;
			unsigned short* h = &destination[index_dst * 4 + 0];
			unsigned char* f = &source[index_src * 4 + 0];

			for (int i = 0; i < 4; i++) {
				/* optimized float to half for pixels:
				 * assumes no negative, no nan, no inf, and sets denormal to 0 */
				union {
					unsigned int i;
					float f;
				} in;
				float fscale = f[i] * scale;
				in.f = (fscale > 0.0f) ? ((fscale < 65504.0f) ? fscale : 65504.0f) : 0.0f;
				int x = in.i;

				int absolute = x & 0x7FFFFFFF;
				int Z = absolute + 0xC8000000;
				int result = (absolute < 0x38800000) ? 0 : Z;
				int rshift = (result >> 13);

				h[i] = (rshift & 0x7FFF);
			}
		}
	}
}
#endif
void TcpConnection::yuv_i420_to_rgb(unsigned char* destination, unsigned char* source, int tile_h, int tile_w)
{

	unsigned char* src_y = source;
	unsigned char* src_u = source + tile_w * tile_h;
	unsigned char* src_v = source + tile_w * tile_h + tile_w * tile_h / 4;

#pragma omp parallel for
	for (int y = 0; y < tile_h; y++) {
		for (int x = 0; x < tile_w; x++) {

			int index_dst = x + y * tile_w;

			// if (x >= tile_w) {
			//    index_dst += tile_h * tile_w;
			//}

			unsigned char* r = &destination[index_dst * 4 + 0];
			unsigned char* g = &destination[index_dst * 4 + 1];
			unsigned char* b = &destination[index_dst * 4 + 2];
			unsigned char* a = &destination[index_dst * 4 + 3];

			// Y
			int index_y = x + y * tile_w;
			// dst_y[index_y] = ((66 * r + 129 * g + 25 * b) >> 8) + 16;
			unsigned char Y = src_y[index_y];

			// U
			// if (x % 2 == 0 && y % 2 == 0) {
			int index_u = (x / 2) + (y / 2) * tile_w / 2;
			// dst_u[index_u] = ((-38 * r + -74 * g + 112 * b) >> 8) + 128;
			//}
			unsigned char U = src_u[index_u];

			// V
			// if (x % 2 == 0 && y % 2 == 0) {
			int index_v = (x / 2) + (y / 2) * tile_w / 2;
			// dst_v[index_v] = ((112 * r + -94 * g + -18 * b) >> 8) + 128;
			//}
			unsigned char V = src_v[index_v];

			unsigned char C = Y - 16;
			unsigned char D = U - 128;
			unsigned char E = V - 128;

			// R = clip((298 * C + 409 * E + 128) >> 8)
			//    G = clip((298 * C - 100 * D - 208 * E + 128) >> 8)
			//    B = clip((298 * C + 516 * D + 128) >> 8)

			*r = (298 * C + 409 * E) >> 8;
			*g = (298 * C - 100 * D - 208 * E) >> 8;
			*b = (298 * C + 516 * D) >> 8;
			*a = 255;
		}
	}
}

void TcpConnection::yuv_i420_to_rgb_half(
	unsigned short* destination, unsigned char* source, int tile_h, int tile_w)
{

	unsigned char* src_y = source;
	unsigned char* src_u = source + tile_w * tile_h;
	unsigned char* src_v = source + tile_w * tile_h + tile_w * tile_h / 4;

#pragma omp parallel for
	for (int y = 0; y < tile_h; y++) {
		for (int x = 0; x < tile_w; x++) {

			int index_dst = x + y * tile_w;

			// if (x >= tile_w) {
			//    index_dst += tile_h * tile_w;
			//}

			// unsigned short* r = &destination[index_dst * 4 + 0];
			// unsigned short* g = &destination[index_dst * 4 + 1];
			// unsigned short* b = &destination[index_dst * 4 + 2];
			// unsigned short* a = &destination[index_dst * 4 + 3];

			// Y
			int index_y = x + y * tile_w;
			// dst_y[index_y] = ((66 * r + 129 * g + 25 * b) >> 8) + 16;
			unsigned char Y = src_y[index_y];

			// U
			// if (x % 2 == 0 && y % 2 == 0) {
			int index_u = (x / 2) + (y / 2) * (tile_w / 2);
			// dst_u[index_u] = ((-38 * r + -74 * g + 112 * b) >> 8) + 128;
			//}
			unsigned char U = src_u[index_u];

			// V
			// if (x % 2 == 0 && y % 2 == 0) {
			int index_v = (x / 2) + (y / 2) * (tile_w / 2);
			// dst_v[index_v] = ((112 * r + -94 * g + -18 * b) >> 8) + 128;
			//}
			unsigned char V = src_v[index_v];

			unsigned char C = Y - 16;
			unsigned char D = U - 128;
			unsigned char E = V - 128;

			// R = clip((298 * C + 409 * E + 128) >> 8)
			//    G = clip((298 * C - 100 * D - 208 * E + 128) >> 8)
			//    B = clip((298 * C + 516 * D + 128) >> 8)

			unsigned char rgba[4];
			rgba[0] = (298 * C + 409 * E) >> 8;
			rgba[1] = (298 * C - 100 * D - 208 * E) >> 8;
			rgba[2] = (298 * C + 516 * D) >> 8;
			rgba[3] = 255;

			//*r = (1.164383 * C + 1.596027 * E) * 65535;
			//*g = (1.164383 * C - (0.391762 * D) - (0.812968 * E)) * 65535;
			//*b = (1.164383 * C + 2.017232 * D) * 65535;
			//*a = 65535;

			float scale = 1.0f / 255.0f;
			unsigned short* h = &destination[index_dst * 4 + 0];
			unsigned char* f = &rgba[0];

			for (int i = 0; i < 4; i++) {
				/* optimized float to half for pixels:
				 * assumes no negative, no nan, no inf, and sets denormal to 0 */
				union {
					unsigned int i;
					float f;
				} in;
				float fscale = f[i] * scale;
				in.f = (fscale > 0.0f) ? ((fscale < 65504.0f) ? fscale : 65504.0f) : 0.0f;
				int x = in.i;

				int absolute = x & 0x7FFFFFFF;
				int Z = absolute + 0xC8000000;
				int result = (absolute < 0x38800000) ? 0 : Z;
				int rshift = (result >> 13);

				h[i] = (rshift & 0x7FFF);
			}
		}
	}
}

#if defined(WITH_CLIENT_GPUJPEG) || defined(WITH_CLIENT_HDR_BLOCK_CODEC) || defined(WITH_CLIENT_LHC)

//#define gpujpeg_decoder_output_set_custom_cuda
#if defined(__HIP_PLATFORM_AMD__)
#include <hip/hip_runtime.h>
#elif defined(GPUJPEG_USE_SYCL)
// SYCL backend - no runtime header needed here
#else
#include <cuda_runtime.h>
#endif

bool is_device_ptr(const void* ptr) {
#if defined(__HIP_PLATFORM_AMD__)
	hipPointerAttribute_t attr;
	hipError_t err = hipPointerGetAttributes(&attr, ptr);

	if (err != hipSuccess)
		return false;  // Not a recognized HIP pointer

	return attr.type == hipMemoryTypeDevice || attr.type == hipMemoryTypeUnified;
#elif defined(GPUJPEG_USE_SYCL)
	// For SYCL, we don't have a straightforward way to check if a pointer is device memory
	// For now, assume all pointers could be device pointers
	// TODO: Implement proper SYCL pointer attribute checking if needed
	return false;
#else
	cudaPointerAttributes attr;
	cudaError_t err = cudaPointerGetAttributes(&attr, ptr);

	if (err != cudaSuccess)
		return false;  // Not a recognized CUDA pointer

	return attr.type == cudaMemoryTypeDevice || attr.type == cudaMemoryTypeManaged;
#endif
}
#endif

#ifdef WITH_CLIENT_GPUJPEG

int TcpConnection::gpujpeg_encode(int width,
	int height,
	int format,
	uint8_t* input_image,
	uint8_t* image_compressed,
	size_t& image_compressed_size,
	int quality)
{
	// set default encode parametrs, after calling, parameters can be tuned (eg. quality)
	struct gpujpeg_parameters param;
	gpujpeg_set_default_parameters(&param);

	if (g_compressed_quality == -1) {
		g_compressed_quality = 75;
		const char* compressed_quality_env = getenv("GPUJPEG_QUALITY");
		if (compressed_quality_env != NULL) {
			g_compressed_quality = atoi(compressed_quality_env);
		}
	}
	// note: param is re-initialized on every call, so the quality has to be set every time
	param.quality = (quality > 0 && quality <= 100) ? quality : g_compressed_quality;

	const char* gpujpeg_verbose_env = getenv("GPUJPEG_VERBOSE");
	if (gpujpeg_verbose_env != NULL) {
		param.verbose = atoi(gpujpeg_verbose_env);
	}

	// here we set image parameters
	struct gpujpeg_image_parameters param_image;
	gpujpeg_image_set_default_parameters(&param_image);
	param_image.width = width;
	param_image.height = height;
	//param_image.comp_count = 4;
	param_image.color_space = GPUJPEG_RGB; // GPUJPEG_YCBCR_BT709;     // GPUJPEG_RGB;
	//param_image.pixel_format = GPUJPEG_444_U8_P012A; // GPUJPEG_444_U8_P0P1P2;  // GPUJPEG_420_U8_P0P1P2; GPUJPEG_RGB, GPUJPEG_444_U8_P012A
	if (format == 8) {
		param_image.pixel_format = GPUJPEG_4444_U8_P0123;
	}
	else if (format == 16) {
		param_image.pixel_format = GPUJPEG_4444_U16_P0123;
	}
	else if (format == 32) {
		param_image.pixel_format = GPUJPEG_4444_F32_P0123;
	}
	else {
		printf("gpujpeg_encode: unsupported format [8,16,32] %d\n", format);
		return 1;
	}
	//param_image.pixel_format = GPUJPEG_444_F32_P012O;

	// create encoder
	if (g_encoder == NULL) {
		if ((g_encoder = gpujpeg_encoder_create(0)) == NULL) {
			return 1;
		}
	}

	struct gpujpeg_encoder_input encoder_input;
	if (is_device_ptr(input_image)) {
		gpujpeg_encoder_input_set_gpu_image(&encoder_input, input_image);
	}
	else {
		gpujpeg_encoder_input_set_image(&encoder_input, input_image);
	}

	// compress the image
	if (gpujpeg_encoder_encode((gpujpeg_encoder*)g_encoder,
		&param,
		&param_image,
		&encoder_input,
		&g_image_compressed,
		&image_compressed_size) != 0) {
		return 1;
	}

	return 0;
}

int TcpConnection::gpujpeg_decode(int width,
	int height,
	int format,
	uint8_t* input_image,
	uint8_t* image_compressed,
	size_t image_compressed_size)
{
	// create decoder
	if (g_decoder == NULL) {
		if ((g_decoder = gpujpeg_decoder_create(0)) == NULL) {
			return 1;
		}
	}

	//gpujpeg_decoder_set_output_format(g_decoder, GPUJPEG_RGB, GPUJPEG_444_U8_P012Z);
	if (format == 8) { //U8 - RGB
		gpujpeg_decoder_set_output_format((gpujpeg_decoder *)g_decoder, GPUJPEG_RGB, GPUJPEG_4444_U8_P0123); //GPUJPEG_444_U8_P012A //GPUJPEG_444_U8_P012Z
	}
	else if (format == 16) { //U16 - RGB
		gpujpeg_decoder_set_output_format((gpujpeg_decoder *)g_decoder, GPUJPEG_RGB, GPUJPEG_4444_U16_P0123); //GPUJPEG_444_U8_P012A //GPUJPEG_444_U8_P012Z
	}
	else if (format == 32) { //FLOAT - RGB
		gpujpeg_decoder_set_output_format((gpujpeg_decoder *)g_decoder, GPUJPEG_RGB, GPUJPEG_4444_F32_P0123); //GPUJPEG_444_U8_P012Z
	}
	else {
		printf("gpujpeg_decode: unsupported format [8,16,32] %d\n", format);
		return 1;
	}
	//gpujpeg_decoder_set_output_format(
	//	g_decoder, GPUJPEG_RGB, GPUJPEG_444_U16_P012O /* GPUJPEG_444_U8_P012Z*/);

	// set decoder default output destination
	gpujpeg_decoder_output decoder_output;
	// gpujpeg_decoder_output_set_default(&decoder_output);
	// gpujpeg_decoder_output_set_custom(&decoder_output, input_image);
//#ifdef gpujpeg_decoder_output_set_custom_cuda	
//	gpujpeg_decoder_output_set_custom_cuda(&decoder_output, input_image);
//#elif defined(gpujpeg_decoder_output_set_custom_hip)
//	gpujpeg_decoder_output_set_custom_hip(&decoder_output, input_image);
//#else
	//gpujpeg_decoder_output_set_custom_cuda(&decoder_output, input_image);
//#endif
	// decoder_output.data = input_image;
	// decoder_output.type = GPUJPEG_DECODER_OUTPUT_CUSTOM_BUFFER;

	if (is_device_ptr(input_image)) {
		gpujpeg_decoder_output_set_custom_cuda(&decoder_output, input_image);
	}
	else {
		gpujpeg_decoder_output_set_custom(&decoder_output, input_image);
	}

	// decompress the image
	uint8_t* image_decompressed = NULL;
	int image_decompressed_size = 0;
	if (gpujpeg_decoder_decode(
		(gpujpeg_decoder*)g_decoder, image_compressed, image_compressed_size, &decoder_output) != 0) {
		return 1;
	}

	return 0;
}
#endif

#ifdef WITH_CLIENT_HDR_BLOCK_CODEC
int TcpConnection::hdr_codec_encode(int width,
	int height,
	int format,
	uint8_t* input_image,
	size_t& image_compressed_size)
{
	// TODO
	format = HDR_BLOCK_CODEC_FORMAT;

	// Map format parameter to HDR codec profile:
	// format == 4  -> 4 bpp (preview quality)
	// format == 8  -> 8 bpp (standard quality)
	// format == 16 -> 16 bpp (high quality)
	HDRCodecProfile profile;
	
	if (format == 4) {
		profile = HDRCodecProfile::HDR_4BPP_PREVIEW;
	}
	else if (format == 8) {
		profile = HDRCodecProfile::HDR_8BPP_ENDPOINTS;
	}
	else if (format == 16) {
		profile = HDRCodecProfile::HDR_16BPP_QUALITY;
	}
	else {
		printf("hdr_codec_encode: unsupported format [4,8,16] %d\n", format);
		return 1;
	}
	
	// Calculate required buffer size
	image_compressed_size = compressed_size_bytes(width, height, profile);
	
	// Allocate compressed buffer if needed
	if (g_hdr_compressed_buffer == NULL || g_hdr_compressed_buffer_size < image_compressed_size) {
		if (g_hdr_compressed_buffer != NULL) {
			cudaFree(g_hdr_compressed_buffer);
		}
		cudaError_t err = cudaMalloc(&g_hdr_compressed_buffer, image_compressed_size);
		if (err != cudaSuccess) {
			printf("hdr_codec_encode: cudaMalloc failed: %s\n", cudaGetErrorString(err));
			return 1;
		}
		g_hdr_compressed_buffer_size = image_compressed_size;
	}
	
	// Check if input_image is a device pointer
	uint8_t* d_input_image = input_image;
	bool need_copy_input = false;
	
	if (!is_device_ptr(input_image)) {
		// Input is on host, need to allocate device buffer and copy
		size_t image_size = width * height * 8; // sizeof(Half4);
		
		if (g_hdr_image_buffer == NULL || g_hdr_image_buffer_size < image_size) {
			if (g_hdr_image_buffer != NULL) {
				cudaFree(g_hdr_image_buffer);
			}
			cudaError_t err = cudaMalloc(&g_hdr_image_buffer, image_size);
			if (err != cudaSuccess) {
				printf("hdr_codec_encode: cudaMalloc for image buffer failed: %s\n", cudaGetErrorString(err));
				return 1;
			}
			g_hdr_image_buffer_size = image_size;
		}
		
		// Copy from host to device
		cudaError_t err = cudaMemcpy(g_hdr_image_buffer, input_image, image_size, cudaMemcpyHostToDevice);
		if (err != cudaSuccess) {
			printf("hdr_codec_encode: cudaMemcpy to device failed: %s\n", cudaGetErrorString(err));
			return 1;
		}
		
		d_input_image = (uint8_t*)g_hdr_image_buffer;
		need_copy_input = true;
	}
	
	// Compress the frame
	compress_frame_cuda(
		reinterpret_cast<const Half4*>(d_input_image),
		g_hdr_compressed_buffer,
		width,
		height,
		profile
	);
	
	// Check for CUDA errors
	cudaError_t err = cudaGetLastError();
	if (err != cudaSuccess) {
		printf("hdr_codec_encode: compress_frame_cuda failed: %s\n", cudaGetErrorString(err));
		return 1;
	}
	
	return 0;
}

int TcpConnection::hdr_codec_decode(int width,
	int height,
	int format,
	uint8_t* output_image,
	uint8_t* compressed_data,
	size_t compressed_size)
{
	// TODO
	format = HDR_BLOCK_CODEC_FORMAT;

	// Map format parameter to HDR codec profile
	HDRCodecProfile profile;
	
	if (format == 4) {
		profile = HDRCodecProfile::HDR_4BPP_PREVIEW;
	}
	else if (format == 8) {
		profile = HDRCodecProfile::HDR_8BPP_ENDPOINTS;
	}
	else if (format == 16) {
		profile = HDRCodecProfile::HDR_16BPP_QUALITY;
	}
	else {
		printf("hdr_codec_decode: unsupported format [4,8,16] %d\n", format);
		return 1;
	}

	// the decoder reads a fixed number of blocks for width x height - a shorter (corrupted or
	// mismatched) frame would make it read past the end of the device buffer
	if (compressed_size < compressed_size_bytes(width, height, profile)) {
		printf("hdr_codec_decode: frame too small (%zu < %zu bytes), skipping\n",
			compressed_size, compressed_size_bytes(width, height, profile));
		return 1;
	}

	// Allocate compressed buffer if needed
	if (g_hdr_compressed_buffer == NULL || g_hdr_compressed_buffer_size < compressed_size) {
		if (g_hdr_compressed_buffer != NULL) {
			cudaFree(g_hdr_compressed_buffer);
		}
		cudaError_t err = cudaMalloc(&g_hdr_compressed_buffer, compressed_size);
		if (err != cudaSuccess) {
			printf("hdr_codec_decode: cudaMalloc failed: %s\n", cudaGetErrorString(err));
			return 1;
		}
		g_hdr_compressed_buffer_size = compressed_size;
	}

	// Copy compressed data from host to device
	cudaError_t err = cudaMemcpy(g_hdr_compressed_buffer, compressed_data, compressed_size, cudaMemcpyHostToDevice);
	if (err != cudaSuccess) {
		printf("recv_gpujpeg: cudaMemcpy failed: %s\n", cudaGetErrorString(err));
		return 1;
	}
	
	// Check if output_image is a device pointer
	uint8_t* d_temp_output = output_image;
	bool need_copy_output = false;
	
	if (!is_device_ptr(output_image)) {
		// Output is on host, need to allocate device buffer
		size_t image_size = width * height * 8;// sizeof(Half4);
		
		if (g_hdr_image_buffer == NULL || g_hdr_image_buffer_size < image_size) {
			if (g_hdr_image_buffer != NULL) {
				cudaFree(g_hdr_image_buffer);
			}
			cudaError_t err = cudaMalloc(&g_hdr_image_buffer, image_size);
			if (err != cudaSuccess) {
				printf("hdr_codec_decode: cudaMalloc for image buffer failed: %s\n", cudaGetErrorString(err));
				return 1;
			}
			g_hdr_image_buffer_size = image_size;
		}
		
		d_temp_output = (uint8_t*)g_hdr_image_buffer;
		need_copy_output = true;
	}
	
	// Decompress the frame
	decompress_frame_cuda(
		g_hdr_compressed_buffer,
		reinterpret_cast<Half4*>(d_temp_output),
		width,
		height,
		profile
	);
	
	// Check for CUDA errors
	err = cudaGetLastError();
	if (err != cudaSuccess) {
		printf("hdr_codec_decode: decompress_frame_cuda failed: %s\n", cudaGetErrorString(err));
		return 1;
	}
	
	// Copy from device to host if needed
	if (need_copy_output) {
		size_t image_size = width * height * 8;// sizeof(Half4);
		err = cudaMemcpy(output_image, g_hdr_image_buffer, image_size, cudaMemcpyDeviceToHost);
		if (err != cudaSuccess) {
			printf("hdr_codec_decode: cudaMemcpy to host failed: %s\n", cudaGetErrorString(err));
			return 1;
		}
	}
	
	return 0;
}
#endif

void TcpConnection::send_gpujpeg(char* dmem, char* pixels, int width, int height, int format)
{
#ifdef WITH_CLIENT_GPUJPEG
	// double t0 = omp_get_wtime();
	size_t frame_size = 0;
	gpujpeg_encode(width, height, format, (uint8_t*)dmem, (uint8_t*)pixels, frame_size);
	// double t1 = omp_get_wtime();
	send_data_data((char*)&frame_size, sizeof(frame_size));
	send_data_data((char*)g_image_compressed, frame_size);
	// double t2 = omp_get_wtime();
	//printf("send_gpujpeg: %f, %f, fps: %f, %f\n", t1 - t0, t2 - t1, 1.0/(t1 - t0), 1.0/(t2 - t1));
#elif defined(WITH_CLIENT_HDR_BLOCK_CODEC)
	// HDR block codec path
	size_t frame_size = 0;
	hdr_codec_encode(width, height, format, (uint8_t*)dmem, frame_size);
	
	// Allocate host buffer for compressed data transfer
	//void* h_compressed = malloc(frame_size);
	//if (h_compressed == NULL) {
	//	printf("send_gpujpeg: malloc failed for %zu bytes\n", frame_size);
	//	return;
	//}
	
	// Copy compressed data from device to host
	cudaError_t err = cudaMemcpy(pixels, g_hdr_compressed_buffer, frame_size, cudaMemcpyDeviceToHost);
	if (err != cudaSuccess) {
		printf("send_gpujpeg: cudaMemcpy failed: %s\n", cudaGetErrorString(err));
		//free(h_compressed);
		return;
	}
	
	// Send compressed data over TCP
	send_data_data((char*)&frame_size, sizeof(frame_size));
	send_data_data((char*)pixels, frame_size);
	
	//free(h_compressed);
#endif
}

void TcpConnection::recv_gpujpeg(char* dmem, char* pixels, int width, int height, int format)
{
#if defined(WITH_CLIENT_GPUJPEG) || defined(WITH_CLIENT_HDR_BLOCK_CODEC)
	// pixels is the client's host frame buffer (width * height * 4 channels): with GPUJPEG the
	// channel size follows the format (8/16/32 bit), the HDR block codec always uses half floats.
	// The compressed size comes from the peer: receive into pixels only if it fits, otherwise into
	// the growable staging buffer, and reject implausible sizes (no overflow of the pixel buffer).
#  ifdef WITH_CLIENT_GPUJPEG
	const size_t capacity = (size_t)width * height * 4 * (format / 8);
#  else
	const size_t capacity = (size_t)width * height * 8;
#  endif
	size_t frame_size = 0;
	recv_data_data((char*)&frame_size, sizeof(frame_size));
	if (is_error())
		return;

	char* compressed = pixels;
	if (frame_size > capacity)
		compressed = (frame_size <= RENDERENGINE_MAX_PAYLOAD_SIZE) ? frame_buffer(frame_size) : NULL;
	if (compressed == NULL) {
		printf("recv_gpujpeg: invalid compressed frame size %zu\n", frame_size);
		g_connection_error = 1;
		return;
	}
#endif

#ifdef WITH_CLIENT_GPUJPEG
	//double t0 = omp_get_wtime();
	recv_data_data(compressed, frame_size);
	//double t1 = omp_get_wtime();
	gpujpeg_decode(width, height, format, (uint8_t*)dmem, (uint8_t*)compressed, frame_size);
	//double t2 = omp_get_wtime();
	// printf("recv_gpujpeg: %f, %f\n", t1 - t0, t2 - t1);
#elif defined(WITH_CLIENT_HDR_BLOCK_CODEC)
	// HDR block codec path: receive the compressed blocks over TCP and decode them on the GPU
	recv_data_data(compressed, frame_size);
	hdr_codec_decode(width, height, format, (uint8_t*)dmem, (uint8_t*)compressed, frame_size);
#endif
}

void TcpConnection::recv_decode(char* dmem, char* pixels, int width, int height, int frame_size)
{
#ifdef WITH_CLIENT_GPUJPEG
	gpujpeg_decode(width, height, 0, (uint8_t*)dmem, (uint8_t*)pixels, frame_size);
#elif defined(WITH_CLIENT_HDR_BLOCK_CODEC)
	// HDR codec decode with default format (8 bpp)
	hdr_codec_decode(width, height, 8, (uint8_t*)dmem, (uint8_t*)pixels, frame_size);
#endif
}

//////////////////////////////////////////////////////////////////////////////////////////////////
// Frame protocol: renderengine_frame_header + payload

char* TcpConnection::frame_buffer(size_t size)
{
	if (g_frame_buffer && g_frame_buffer_size >= size)
		return g_frame_buffer;

	if (g_frame_buffer) {
#ifdef WITH_CLIENT_LHC
		if (g_frame_buffer_pinned)
			cudaFreeHost(g_frame_buffer);
		else
#endif
			free(g_frame_buffer);
	}
	g_frame_buffer = NULL;
	g_frame_buffer_size = 0;
	g_frame_buffer_pinned = false;

	size_t alloc = size + size / 8 + 4096;
#ifdef WITH_CLIENT_LHC
	if (cudaHostAlloc((void**)&g_frame_buffer, alloc, cudaHostAllocDefault) == cudaSuccess) {
		g_frame_buffer_pinned = true;
	}
	else {
		cudaGetLastError();
		g_frame_buffer = NULL;
	}
#endif
	if (g_frame_buffer == NULL)
		g_frame_buffer = (char*)malloc(alloc);

	if (g_frame_buffer)
		g_frame_buffer_size = alloc;
	return g_frame_buffer;
}

void TcpConnection::reset_stream()
{
	g_unread.clear();
	g_unread_pos = 0;

#ifdef WITH_CLIENT_LHC
	if (g_lhc_encoder)
		((HalfCodec*)g_lhc_encoder)->reset();
	if (g_lhc_decoder)
		((HalfCodec*)g_lhc_decoder)->reset();
#endif
}

int TcpConnection::set_display_lut(const float* lut, int size, float log2_min, float log2_max)
{
#ifdef WITH_CLIENT_LHC
	if (g_display_transform == NULL)
		g_display_transform = new DisplayTransform();
	return ((DisplayTransform*)g_display_transform)->set_lut(lut, size, log2_min, log2_max);
#else
	printf("set_display_lut: not compiled with WITH_CLIENT_LHC (CUDA)\n");
	return 1;
#endif
}

int TcpConnection::send_frame(const renderengine_stream_settings& settings, char* pixels, int width, int height)
{
	renderengine_frame_header header;
	header.codec = settings.codec;
	header.width = width;
	header.height = height;
	header.pixel_bits = 16;
	header.display_referred = 0;

	const size_t raw_half_bytes = (size_t)width * height * 8;
	const char* payload = NULL;
	size_t payload_size = 0;

#ifdef WITH_CLIENT_LHC
	const bool on_device = is_device_ptr(pixels);
#else
	const bool on_device = false;
#endif

	if (header.codec == RENDERENGINE_CODEC_LHC) {
#ifdef WITH_CLIENT_LHC
		if (g_lhc_encoder == NULL)
			g_lhc_encoder = new HalfCodec();
		HalfCodec* enc = (HalfCodec*)g_lhc_encoder;
		if (settings.request_keyframe)
			enc->reset();
		const int mbits = settings.quality > 0 ? settings.quality : LHC_MANTISSA_BITS_DEFAULT;
		const uint8_t* stream = NULL;
		if (enc->encode(pixels, width, height, mbits, &stream, &payload_size) == 0) {
			payload = (const char*)stream;
		}
		else {
			printf("send_frame: LHC encode failed, sending raw half\n");
			enc->reset();
			header.codec = RENDERENGINE_CODEC_RAW_HALF;
		}
#else
		printf("send_frame: LHC codec not compiled in, sending raw half\n");
		header.codec = RENDERENGINE_CODEC_RAW_HALF;
#endif
	}
	else if (header.codec == RENDERENGINE_CODEC_JPEG_DISPLAY) {
#if defined(WITH_CLIENT_LHC) && defined(WITH_CLIENT_GPUJPEG)
		if (g_display_transform == NULL)
			g_display_transform = new DisplayTransform();
		void* d_rgba8 = NULL;
		size_t jpeg_size = 0;
		if (((DisplayTransform*)g_display_transform)->apply(pixels, width, height, settings.exposure, settings.gamma, &d_rgba8) == 0 &&
			gpujpeg_encode(width, height, 8, (uint8_t*)d_rgba8, NULL, jpeg_size, settings.quality) == 0) {
			payload = (const char*)g_image_compressed;
			payload_size = jpeg_size;
			header.pixel_bits = 8;
			header.display_referred = 1;
		}
		else {
			printf("send_frame: color managed JPEG failed, sending raw half\n");
			header.codec = RENDERENGINE_CODEC_RAW_HALF;
		}
#else
		printf("send_frame: JPEG_DISPLAY needs WITH_CLIENT_GPUJPEG and CUDA, sending raw half\n");
		header.codec = RENDERENGINE_CODEC_RAW_HALF;
#endif
	}
	else if (header.codec != RENDERENGINE_CODEC_RAW_HALF) {
		printf("send_frame: unknown codec %d, sending raw half\n", header.codec);
		header.codec = RENDERENGINE_CODEC_RAW_HALF;
	}

	if (header.codec == RENDERENGINE_CODEC_RAW_HALF) {
		payload_size = raw_half_bytes;
		if (on_device) {
#ifdef WITH_CLIENT_LHC
			char* buf = frame_buffer(raw_half_bytes);
			if (buf == NULL || cudaMemcpy(buf, pixels, raw_half_bytes, cudaMemcpyDeviceToHost) != cudaSuccess) {
				printf("send_frame: cannot download the frame\n");
				g_connection_error = 1;
				return header.codec;
			}
			payload = buf;
#endif
		}
		else {
			payload = pixels;
		}
	}

	header.payload_size = payload_size;
	send_data_data((char*)&header, sizeof(header));
	if (payload_size > 0)
		send_data_data((char*)payload, payload_size);

	return header.codec;
}

char* TcpConnection::recv_frame_payload(const renderengine_frame_header& header)
{
	if (header.magic != RENDERENGINE_FRAME_MAGIC) {
		printf("recv_frame: wrong frame magic 0x%08x - protocol mismatch between client and server\n", header.magic);
		g_connection_error = 1;
		return NULL;
	}

	// untrusted size: bound it before allocating/receiving (also avoids a size overflow in frame_buffer)
	if (header.payload_size > RENDERENGINE_MAX_PAYLOAD_SIZE) {
		printf("recv_frame: invalid payload size %llu\n", header.payload_size);
		g_connection_error = 1;
		return NULL;
	}

	char* buf = frame_buffer((size_t)header.payload_size);
	if (buf == NULL) {
		printf("recv_frame: cannot allocate %llu bytes\n", header.payload_size);
		g_connection_error = 1;
		return NULL;
	}
	recv_data_data(buf, (size_t)header.payload_size);
	if (is_error())
		return NULL;

	return buf;
}

int TcpConnection::decode_frame(const renderengine_frame_header& header, char* buf,
	char* dmem, char* pixels, int width, int height, int pixel_bits)
{
	if (header.width != width || header.height != height || header.pixel_bits != pixel_bits) {
		// e.g. the viewport was resized meanwhile - the next frame will match
		printf("recv_frame: skipping frame %dx%d/%d bit (expected %dx%d/%d bit)\n",
			header.width, header.height, header.pixel_bits, width, height, pixel_bits);
		return 1;
	}

	const size_t out_bytes = (size_t)width * height * 4 * (pixel_bits / 8);
	void* out = dmem ? (void*)dmem : (void*)pixels;

	switch (header.codec) {
	case RENDERENGINE_CODEC_RAW_HALF:
		if (header.payload_size != out_bytes)
			return 1;
#ifdef WITH_CLIENT_LHC
		if (dmem) {
			if (cudaMemcpy(dmem, buf, out_bytes, cudaMemcpyHostToDevice) != cudaSuccess)
				return 1;
			return 0;
		}
#endif
		memcpy(pixels, buf, out_bytes);
		return 0;

	case RENDERENGINE_CODEC_LHC:
#ifdef WITH_CLIENT_LHC
		if (g_lhc_decoder == NULL)
			g_lhc_decoder = new HalfCodec();
		if (((HalfCodec*)g_lhc_decoder)->decode((const uint8_t*)buf, (size_t)header.payload_size, out, width, height) != 0)
			return 2;
		return 0;
#else
		printf("recv_frame: LHC codec not compiled in\n");
		return 1;
#endif

	case RENDERENGINE_CODEC_JPEG_DISPLAY:
#ifdef WITH_CLIENT_GPUJPEG
		return gpujpeg_decode(width, height, 8, (uint8_t*)out, (uint8_t*)buf, (size_t)header.payload_size) == 0 ? 0 : 1;
#else
		printf("recv_frame: GPUJPEG not compiled in\n");
		return 1;
#endif

	default:
		printf("recv_frame: unknown codec %d\n", header.codec);
		return 1;
	}
}

int TcpConnection::recv_frame(char* dmem, char* pixels, int width, int height, int pixel_bits,
	renderengine_frame_header* out_header)
{
	renderengine_frame_header header;
	recv_data_data((char*)&header, sizeof(header));
	if (is_error())
		return 1;

	char* buf = recv_frame_payload(header);
	if (buf == NULL)
		return 1;

	if (out_header)
		*out_header = header;

	return decode_frame(header, buf, dmem, pixels, width, height, pixel_bits);
}

void TcpConnection::unread(const char* data, size_t size)
{
	// keep the bytes that were not consumed yet behind the new ones
	std::string rest = g_unread.substr(g_unread_pos);
	g_unread.assign(data, size);
	g_unread += rest;
	g_unread_pos = 0;
}

void TcpConnection::discard(size_t size)
{
	char tmp[65536];
	while (size > 0 && !is_error()) {
		const size_t n = size < sizeof(tmp) ? size : sizeof(tmp);
		recv_data_data(tmp, n);
		size -= n;
	}
}

bool TcpConnection::wait_readable(int timeout_ms)
{
	if (g_unread_pos < g_unread.size())
		return true;

	init_port();
	const int id = g_client_id_data[g_port_offset];
	if (id == -1 || is_error())
		return false;

	fd_set readfds;
	FD_ZERO(&readfds);
	FD_SET(id, &readfds);
	timeval tv;
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	return select(id + 1, &readfds, NULL, NULL, &tv) > 0;
}

void TcpConnection::set_port_offset(int offset)
{
	init_port();
	g_port_offset = offset;
}

void TcpConnection::save_bmp(
	int width,
	int height,	
	char* pixels,
	int step)
{
	const char* fn = std::getenv("BRAAS_HPC_BMP");
	if (fn == NULL) {
		printf("missing bmp file\n");
		return;
	}

	if (pixels == NULL) {
		printf("pixels is empty\n");
		return;
	}

	char filename[1024];

	// the prefix comes from the environment: bound the write
	snprintf(filename, sizeof(filename), "%s_%d_pixels.bmp", fn, step);

	int extrabytes = 4 - ((width * 3) % 4);
	if (extrabytes == 4)
		extrabytes = 0;

	int paddedsize = ((width * 3) + extrabytes) * height;

	unsigned int headers[13];
	headers[0] = paddedsize + 54;
	headers[1] = 0;
	headers[2] = 54;
	headers[3] = 40;
	headers[4] = width;
	headers[5] = height;

	headers[7] = 0;
	headers[8] = paddedsize;
	headers[9] = 0;
	headers[10] = 0;
	headers[11] = 0;
	headers[12] = 0;

	FILE* outfile = fopen(filename, "wb+");
	if (outfile == NULL) {
		printf("cannot open %s\n", filename);
		return;
	}

	fprintf(outfile, "BM");

	for (int n = 0; n <= 5; n++) {
		fprintf(outfile, "%c", headers[n] & 0x000000FF);
		fprintf(outfile, "%c", (headers[n] & 0x0000FF00) >> 8);
		fprintf(outfile, "%c", (headers[n] & 0x00FF0000) >> 16);
		fprintf(outfile, "%c", (headers[n] & (unsigned int)0xFF000000) >> 24);
	}

	fprintf(outfile, "%c", 1);
	fprintf(outfile, "%c", 0);
	fprintf(outfile, "%c", 24);
	fprintf(outfile, "%c", 0);

	for (int n = 7; n <= 12; n++) {
		fprintf(outfile, "%c", headers[n] & 0x000000FF);
		fprintf(outfile, "%c", (headers[n] & 0x0000FF00) >> 8);
		fprintf(outfile, "%c", (headers[n] & 0x00FF0000) >> 16);
		fprintf(outfile, "%c", (headers[n] & (unsigned int)0xFF000000) >> 24);
	}

	for (int y = 0; y < height; y++) {
		for (int x = 0; x < width; x++) {
			size_t index = (0 + x + y * width) * 4;
			unsigned char* byte_result = (unsigned char*)pixels + index;

			fprintf(outfile, "%c", byte_result[2]);
			fprintf(outfile, "%c", byte_result[1]);
			fprintf(outfile, "%c", byte_result[0]);
		}
		if (extrabytes) {
			for (int n = 1; n <= extrabytes; n++) {
				fprintf(outfile, "%c", 0);
			}
		}
	}

	fclose(outfile);

	printf("Saved: %s\n", filename);
}

