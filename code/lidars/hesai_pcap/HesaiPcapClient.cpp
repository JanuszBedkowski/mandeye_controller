#include "lidars/hesai_pcap/HesaiPcapClient.h"
#include "chunk_feedback.h"
#include "save_data.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace mandeye
{
namespace
{
constexpr uint16_t kHesaiUdpPort = 2368; // same as HesaiClient
constexpr const char* kDefaultLidarIp = "192.168.1.201"; // same as HesaiClient
constexpr int kDefaultZstdLevel = 3; // ~8x smaller files, ~5% of one Pi core at 10 MB/s

// PTC 1.0 (hesai_sdk libhesai/PtcParser/include/ptc_1_0_parser.h): header 0x47 0x74, command, return code,
// big-endian payload length, then the payload
constexpr uint16_t kPtcPort = 9347;
constexpr uint8_t kPtcGetLidarCalibration = 0x05; // PtcClient kPTCGetLidarCalibration
constexpr uint32_t kPtcMaxPayload = 1u << 20;
constexpr const char* kCorrectionFileName = "correction.dat";

// PandarXT UDP protocol 6.1 (hesai_sdk libhesai/UdpProtocol/udp_protocol_v6_1.h)
constexpr size_t kPreHeaderSize = 6; // 0xEE 0xFF, version major, minor, status info version, reserved
constexpr size_t kHeaderSize = 6; // laser num, block num, first block return, dist unit, echo num, flags
constexpr size_t kAzimuthSize = 2;
constexpr size_t kChannelSize = 4; // distance (2), reflectivity, confidence
constexpr size_t kTailSize = 28;
constexpr uint8_t kFlagSequenceNumber = 0x01;
// offsets in the tail: 3 x reserved (3 B each), shutdown, return mode, motor speed, UTC (6), timestamp, factory info, sequence
constexpr size_t kTailReturnMode = 10;
constexpr size_t kTailMotorSpeed = 11;
constexpr size_t kTailUtc = 13;
constexpr size_t kTailTimestamp = 19;
constexpr size_t kTailSequence = 24;

constexpr double kSyncedMaxDiffSec = 1.0; // same criterion as HesaiClient
constexpr auto kSyncedMaxPacketAge = std::chrono::seconds(1);
constexpr uint32_t kSequenceRestartThreshold = 1000000; // a larger jump is a lidar restart, not a loss

uint16_t readLe16(const uint8_t* p)
{
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t readLe32(const uint8_t* p)
{
	return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

int64_t steadyNowNs()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

//! One PTC 1.0 query without request payload; the response payload goes to `payload`
bool ptcQuery(const std::string& lidarIp, uint8_t command, std::vector<uint8_t>& payload, std::string& error)
{
	const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if(fd < 0)
	{
		error = std::string("socket: ") + std::strerror(errno);
		return false;
	}
	const timeval timeout{3, 0}; // SO_SNDTIMEO also bounds connect() on Linux
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	auto receiveExactly = [&](uint8_t* out, size_t size) {
		while(size > 0)
		{
			const ssize_t received = recv(fd, out, size, 0);
			if(received <= 0)
			{
				error = received == 0 ? std::string("connection closed by lidar") : std::string("recv: ") + std::strerror(errno);
				return false;
			}
			out += received;
			size -= static_cast<size_t>(received);
		}
		return true;
	};

	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(kPtcPort);
	bool ok = inet_pton(AF_INET, lidarIp.c_str(), &address.sin_addr) == 1;
	if(!ok)
	{
		error = "invalid lidar IP '" + lidarIp + "'";
	}
	if(ok && connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
	{
		error = "connect " + lidarIp + ":" + std::to_string(kPtcPort) + ": " + std::strerror(errno);
		ok = false;
	}
	const uint8_t request[8] = {0x47, 0x74, command, 0, 0, 0, 0, 0};
	if(ok && send(fd, request, sizeof(request), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(request)))
	{
		error = std::string("send: ") + std::strerror(errno);
		ok = false;
	}
	uint8_t header[8];
	ok = ok && receiveExactly(header, sizeof(header));
	if(ok && (header[0] != 0x47 || header[1] != 0x74 || header[2] != command || header[3] != 0))
	{
		error = "PTC command " + std::to_string(command) + " refused, return code " + std::to_string(header[3]);
		ok = false;
	}
	if(ok)
	{
		const uint32_t length = (uint32_t(header[4]) << 24) | (uint32_t(header[5]) << 16) | (uint32_t(header[6]) << 8) | uint32_t(header[7]);
		if(length == 0 || length > kPtcMaxPayload)
		{
			error = "PTC payload length " + std::to_string(length);
			ok = false;
		}
		else
		{
			payload.resize(length);
			ok = receiveExactly(payload.data(), length);
		}
	}
	::close(fd);
	return ok;
}
} // namespace

HesaiPcapClient::HesaiPcapClient()
	: m_recorder(kHesaiUdpPort)
{
	const char* lidarIp = std::getenv("MANDEYE_HESAI_LIDAR_IP");
	m_lidarIp = lidarIp != nullptr ? lidarIp : kDefaultLidarIp;
	// zstd compressed .pcap.zstd by default; MANDEYE_PCAP_ZSTD: 0 / off / false / no: plain .pcap, a number: that level
	int zstdLevel = kDefaultZstdLevel;
	if(const char* zstd = std::getenv("MANDEYE_PCAP_ZSTD"); zstd != nullptr)
	{
		const std::string value = zstd;
		if(!value.empty() && std::all_of(value.begin(), value.end(), ::isdigit))
		{
			zstdLevel = std::atoi(value.c_str());
		}
		else if(value == "off" || value == "false" || value == "no")
		{
			zstdLevel = 0;
		}
	}
	m_recorder.setZstdLevel(zstdLevel);
	std::cout << "HesaiPcapClient: "
			  << (m_recorder.zstdLevel() > 0 ? "zstd level " + std::to_string(m_recorder.zstdLevel()) + ", .pcap.zstd files" : "uncompressed .pcap files")
			  << std::endl;
	m_recorder.setPacketCallback([this](const uint8_t* data, size_t size, const timespec& receiveTime) { onPacket(data, size, receiveTime); });
	m_recorder.setFileFinishedCallback([](const std::string& path, bool ok, const PcapUdpRecorder::FileStats& stats) {
		char line[256];
		snprintf(line,
				 sizeof(line),
				 " (%llu packets, %.1f MB -> %.1f MB = %.2fx, save %.3f s [compress %.3f, write %.3f, sync %.3f] of %.1f s = %.1f%%)",
				 static_cast<unsigned long long>(stats.packets),
				 stats.bytesRaw / 1e6,
				 stats.bytesOnDisk / 1e6,
				 stats.compressionRatio(),
				 stats.saveSec(),
				 stats.compressSec,
				 stats.writeSec,
				 stats.syncSec,
				 stats.durationSec,
				 stats.savePercent());
		std::cout << "HesaiPcapClient: " << (ok ? "saved " : "FAILED to save ") << path << line << std::endl;
		// per-chunk beep once the pcap is on disk; on its own thread, the beep blocks and must not hold up the writer
		std::thread([path, ok]() { onChunkSaved(path, ok); }).detach();
	});
}

HesaiPcapClient::~HesaiPcapClient()
{
	m_recorder.stop();
	if(m_correctionThread.joinable())
	{
		m_correctionThread.join();
	}
}

bool HesaiPcapClient::startListener(const std::string& interfaceIp)
{
	std::cout << "HesaiPcapClient: recording raw UDP from port " << kHesaiUdpPort << " (interface " << interfaceIp << " not used, listening on all)"
			  << ", lidar " << m_lidarIp << std::endl;
	saveCorrectionAsync(""); // cache a copy early, in case the lidar does not answer at scan start
	return m_recorder.start();
}

void HesaiPcapClient::saveCorrectionAsync(const std::string& directory)
{
	if(m_correctionThread.joinable())
	{
		m_correctionThread.join(); // a previous query ends within its socket timeouts
	}
	m_correctionThread = std::thread([this, directory]() {
		std::vector<uint8_t> correction;
		std::string error;
		const bool fetched = ptcQuery(m_lidarIp, kPtcGetLidarCalibration, correction, error);
		{
			std::lock_guard<std::mutex> lock(m_correctionMutex);
			if(fetched)
			{
				m_correctionCache = correction;
				m_correctionError.clear();
			}
			else
			{
				correction = m_correctionCache; // last good copy, may be empty
				m_correctionError = error;
			}
		}
		if(!fetched)
		{
			std::cerr << "HesaiPcapClient: reading the correction from the lidar failed: " << error
					  << (correction.empty() ? "" : ", using the last good copy") << std::endl;
		}
		if(directory.empty() || correction.empty())
		{
			return;
		}
		// write next to the chunks; a temporary name first, so a reader never sees a partial file
		const std::filesystem::path path = std::filesystem::path(directory) / kCorrectionFileName;
		const std::string temporary = path.string() + ".tmp";
		std::error_code renameError;
		{
			std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
			out.write(reinterpret_cast<const char*>(correction.data()), static_cast<std::streamsize>(correction.size()));
			out.close();
			if(!out)
			{
				renameError = std::make_error_code(std::errc::io_error);
			}
		}
		if(!renameError)
		{
			std::filesystem::rename(temporary, path, renameError);
		}
		std::lock_guard<std::mutex> lock(m_correctionMutex);
		if(renameError)
		{
			m_correctionError = "write " + path.string() + ": " + renameError.message();
			std::cerr << "HesaiPcapClient: " << m_correctionError << std::endl;
			return;
		}
		m_correctionFile = path.string();
		m_correctionSource = fetched ? "lidar" : "cache";
		m_correctionBytes = correction.size();
		std::cout << "HesaiPcapClient: saved " << path << " (" << correction.size() << " B from the " << m_correctionSource << ")" << std::endl;
	});
}

void HesaiPcapClient::stopListener()
{
	m_recorder.stop();
}

std::pair<LidarPointsBufferPtr, LidarIMUBufferPtr> HesaiPcapClient::retrieveData()
{
	return {std::make_shared<LidarPointsBuffer>(), std::make_shared<LidarIMUBuffer>()};
}

void HesaiPcapClient::startRawChunk(const std::string& directory, int chunk)
{
	// first: the call time is the file boundary
	m_recorder.startFile(getPcapFilePath(directory, chunk) + (m_recorder.zstdLevel() > 0 ? ".zstd" : ""));
	if(directory != m_correctionDirectory)
	{
		m_correctionDirectory = directory; // once per scan directory (continuous or stop scans)
		saveCorrectionAsync(directory);
	}
}

void HesaiPcapClient::stopRawChunks()
{
	m_recorder.closeFile();
}

bool HesaiPcapClient::isSynced()
{
	const bool fresh = steadyNowNs() - m_lastPacketSteadyNs.load() < std::chrono::nanoseconds(kSyncedMaxPacketAge).count();
	return m_packetsValid.load() > 0 && fresh && m_timeDiff.load() < kSyncedMaxDiffSec;
}

double HesaiPcapClient::packetTime(const uint8_t* tail)
{
	const uint8_t* utc = tail + kTailUtc;
	const double micros = readLe32(tail + kTailTimestamp);
	if(utc[0] != 0)
	{
		// year-1900, month, day, hour, minute, second; mktime only when the second changes
		if(!std::equal(m_lastUtc.begin(), m_lastUtc.end(), utc))
		{
			std::copy(utc, utc + m_lastUtc.size(), m_lastUtc.begin());
			std::tm t{};
			t.tm_year = utc[0] < 70 ? utc[0] + 100 : utc[0];
			t.tm_mon = utc[1] - 1;
			t.tm_mday = utc[2];
			t.tm_hour = utc[3];
			t.tm_min = utc[4];
			t.tm_sec = utc[5];
			m_lastUtcSeconds = static_cast<double>(timegm(&t));
		}
		return m_lastUtcSeconds + micros * 1e-6;
	}
	// otherwise bytes 2..5 hold Unix seconds, big endian
	const uint32_t seconds = (uint32_t(utc[2]) << 24) | (uint32_t(utc[3]) << 16) | (uint32_t(utc[4]) << 8) | uint32_t(utc[5]);
	return seconds + micros * 1e-6;
}

void HesaiPcapClient::onPacket(const uint8_t* data, size_t size, const timespec& receiveTime)
{
	if(size < kPreHeaderSize + kHeaderSize + kTailSize || data[0] != 0xEE || data[1] != 0xFF)
	{
		m_packetsInvalid++; // not a point cloud packet (or another sender on the port)
		return;
	}
	const uint8_t* header = data + kPreHeaderSize;
	const int laserNum = header[0];
	const int blockNum = header[1];
	const size_t tailOffset = kPreHeaderSize + kHeaderSize + size_t(blockNum) * (kAzimuthSize + kChannelSize * size_t(laserNum));
	if(tailOffset + kTailSize > size)
	{
		m_packetsInvalid++;
		return;
	}
	const uint8_t* tail = data + tailOffset;

	const double lidarTime = packetTime(tail);
	const double receive = double(receiveTime.tv_sec) + double(receiveTime.tv_nsec) * 1e-9;
	m_lidarTime = lidarTime;
	m_timeDiff = std::abs(receive - lidarTime);
	m_lastPacketSteadyNs = steadyNowNs();

	if(header[5] & kFlagSequenceNumber)
	{
		const uint32_t sequence = readLe32(tail + kTailSequence);
		if(m_haveSequence)
		{
			const uint32_t missing = sequence - (m_lastSequence + 1); // unsigned: handles wrap-around
			if(missing != 0)
			{
				if(missing < kSequenceRestartThreshold)
				{
					m_sequenceGaps++;
					m_packetsLostBySequence += missing;
				}
				else
				{
					m_sequenceRestarts++;
				}
			}
		}
		m_lastSequence = sequence;
		m_haveSequence = true;
	}

	m_laserNum = laserNum;
	m_blockNum = blockNum;
	m_echoNum = header[4];
	m_returnMode = tail[kTailReturnMode];
	m_motorSpeedRpm = readLe16(tail + kTailMotorSpeed);
	m_packetSize = static_cast<int>(size);
	m_packetsValid++;
}

nlohmann::json HesaiPcapClient::produceStatus()
{
	nlohmann::json status;
	status["time_diff"] = m_timeDiff.load();
	status["timestamp_sec"] = m_lidarTime.load();
	status["packets_valid"] = m_packetsValid.load();
	status["packets_invalid"] = m_packetsInvalid.load();
	status["sequence_gaps"] = m_sequenceGaps.load();
	status["packets_lost_by_sequence"] = m_packetsLostBySequence.load();
	status["sequence_restarts"] = m_sequenceRestarts.load();
	status["laser_num"] = m_laserNum.load();
	status["block_num"] = m_blockNum.load();
	status["echo_num"] = m_echoNum.load();
	status["return_mode"] = m_returnMode.load();
	status["motor_speed_rpm"] = m_motorSpeedRpm.load();
	status["packet_size"] = m_packetSize.load();

	nlohmann::json data;
	data["is_synced"] = isSynced();
	data["HesaiPcapClient"]["status"] = status;
	data["HesaiPcapClient"]["recorder"] = m_recorder.produceStatus();
	{
		std::lock_guard<std::mutex> lock(m_correctionMutex);
		nlohmann::json correction;
		correction["lidar_ip"] = m_lidarIp;
		correction["file"] = m_correctionFile;
		correction["bytes"] = m_correctionBytes;
		correction["source"] = m_correctionSource;
		correction["cached_bytes"] = m_correctionCache.size();
		correction["error"] = m_correctionError;
		data["HesaiPcapClient"]["correction"] = correction;
	}
	data["counters"]["lidar"] = m_packetsValid.load();
	data["counters"]["imu"] = 0;
	return data;
}
} // namespace mandeye
