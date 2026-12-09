#pragma once

#include "lidars/BaseLidarClient.h"
#include "lidars/LidarIdRegistry.h"
#include "livox_lidar_def.h"
#include "utils/TimeStampProvider.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <thread>
namespace mandeye
{

class LivoxClient : public BaseLidarClient
{
public:
	nlohmann::json produceStatus() override;

	//! starts LivoxSDK2, interface is IP of listen interface (IP of network cards with Livox connected
	bool startListener(const std::string& interfaceIp) override;

	//! Start log to memory data from Lidar and IMU
	void startLog() override;

	//! Stops log to memory data from Lidar and IMU
	void stopLog() override;

	std::pair<LidarPointsBufferPtr, LidarIMUBufferPtr> retrieveData() override;

	//! Return current mapping from serial number to lidar id
	std::unordered_map<uint32_t, std::string> getSerialNumberToLidarIdMapping() const override;

	//! Returns if Lidar is synced (PPS or PTP)
	bool isSynced() override;

	//! Returns true if a point cloud packet arrived within the last kDataFlowTimeout
	bool isDataFlowing() const override;

	// mandeye_utils::TimeStampProvider overrides ...
	double getTimestamp() override;
	double getSessionDuration() override;
	double getSessionStart() override;
	void initializeDuration() override;
	// periodically ask lidars for status
	void testThread();

private:
	bool isDone{false};
	std::thread m_livoxWatchThread;
	std::mutex m_bufferImuMutex;
	std::mutex m_bufferLidarMutex;

	LidarPointsBufferPtr m_bufferLivoxPtr{nullptr};
	LidarIMUBufferPtr m_bufferIMUPtr{nullptr};

	std::mutex m_timestampMutex;
	uint64_t m_timestamp{0};
	uint64_t m_elapsed{0};

	//! steady_clock time (ns since its epoch) of the last point cloud packet, 0 if none yet
	std::atomic<int64_t> m_lastPointPacketSteadyNs{0};
	static constexpr std::chrono::seconds kDataFlowTimeout{2};
	std::optional<uint64_t> m_sessionStart;

	static void saveTimeStamp(LivoxClient* client, uint64_t timestamp);
	//! Multilovx support
	//! Guards m_LivoxLidarInfo, m_LivoxLidarWorkMode, m_LivoxLidarTimeSync, m_handleToSerialNumber and m_serialNumbers.
	//! These are written by the SDK command thread (lidar reported, query responses) and read by the status.
	//! Lock order: m_lidarInfoMutex, then the buffer mutexes, then m_timestampMutex or m_packetCountersMutex.
	mutable std::mutex m_lidarInfoMutex;
	//! Guards the per-lidar packet counters and last timestamps. They are updated for every packet by the SDK data
	//! thread, so this lock is separate from m_lidarInfoMutex (held by the watch thread during SDK calls).
	//! Leaf lock: no other lock is taken while it is held.
	std::mutex m_packetCountersMutex;
	std::unordered_map<uint32_t, uint64_t> m_recivedImuMsgs;
	std::unordered_map<uint32_t, uint64_t> m_recivedPointMessages;
	std::unordered_map<uint32_t, LivoxLidarInfo> m_LivoxLidarInfo;
	std::unordered_map<uint32_t, int32_t> m_LivoxLidarWorkMode;
	std::unordered_map<uint32_t, int32_t> m_LivoxLidarTimeSync;

	std::unordered_map<uint32_t, uint64_t> m_handleToLastTimestamp;
	std::unordered_map<uint32_t, std::string> m_handleToSerialNumber;
	double m_time_diff;
	//! This is a set of serial numbers that we have already seen, reported in the status
	std::set<std::string> m_serialNumbers;
	//! Lidar ids, fixed from the first startLog() until the program exits
	LidarIdRegistry m_lidarIds;

	//! written by startListener(), read by the status from another thread
	std::atomic<bool> init_succes{false};

	//! converts a handle to a lidar id. The logic is as follows:
	//! before the first startLog() id is zero for lidar with smallest Serial number;
	//! from the first startLog() the ids do not change, a lidar reported later gets the next free id
	//! @param handle the handle to convert
	uint16_t handleToLidarId(uint32_t handle) const;

	static constexpr char config[] =
		R"(
{
	"MID360s": {
		"lidar_net_info" : {
			"cmd_data_port": 56100,
			"push_msg_port": 56200,
			"point_data_port": 56300,
			"imu_data_port": 56400,
			"log_data_port": 56500
		},
		"host_net_info" : {
			"cmd_data_ip" : "${HOSTIP}",
			"cmd_data_port": 56101,
			"push_msg_ip": "${HOSTIP}",
			"push_msg_port": 56201,
			"point_data_ip": "${HOSTIP}",
			"point_data_port": 56301,
			"imu_data_ip" : "${HOSTIP}",
			"imu_data_port": 56401,
			"log_data_ip" : "${HOSTIP}",
			"log_data_port": 56501
		}
	},
	"MID360": {
		"lidar_net_info" : {
			"cmd_data_port": 56100,
			"push_msg_port": 56200,
			"point_data_port": 56300,
			"imu_data_port": 56400,
			"log_data_port": 56500
		},
		"host_net_info" : {
			"cmd_data_ip" : "${HOSTIP}",
			"cmd_data_port": 56101,
			"push_msg_ip": "${HOSTIP}",
			"push_msg_port": 56201,
			"point_data_ip": "${HOSTIP}",
			"point_data_port": 56301,
			"imu_data_ip" : "${HOSTIP}",
			"imu_data_port": 56401,
			"log_data_ip" : "${HOSTIP}",
			"log_data_port": 56501
		}
	},
	"HAP": {
		"lidar_net_info" : {
			"cmd_data_port": 56000,
			"push_msg_port": 0,
			"point_data_port": 57000,
			"imu_data_port": 58000,
			"log_data_port": 59000
		},
		"host_net_info" : {
			"cmd_data_ip" : "${HOSTIP}",
			"cmd_data_port": 56000,
			"push_msg_ip": "",
			"push_msg_port": 0,
			"point_data_ip": "${HOSTIP}",
			"point_data_port": 57000,
			"imu_data_ip" : "${HOSTIP}",
			"imu_data_port": 58000,
			"log_data_ip" : "",
			"log_data_port": 59000
		}
	}
}

)";

	// callbacks
	static void PointCloudCallback(uint32_t handle, const uint8_t dev_type, LivoxLidarEthernetPacket* data, void* client_data);

	static void ImuDataCallback(uint32_t handle, const uint8_t dev_type, LivoxLidarEthernetPacket* data, void* client_data);

	static void WorkModeCallback(livox_status status, uint32_t handle, LivoxLidarAsyncControlResponse* response, void* client_data);

	static void SetIpInfoCallback(livox_status status, uint32_t handle, LivoxLidarAsyncControlResponse* response, void* client_data);

	static void RebootCallback(livox_status status, uint32_t handle, LivoxLidarRebootResponse* response, void* client_data);

	static void QueryInternalInfoCallback(livox_status status, uint32_t handle, LivoxLidarDiagInternalInfoResponse* packet, void* client_data);

	static void LidarInfoChangeCallback(const uint32_t handle, const LivoxLidarInfo* info, void* client_data);
};

} // namespace mandeye
extern "C" void* create_livox_client()
{
	return new mandeye::LivoxClient();
}

extern "C" void destroy_livox_client(void* ptr)
{
	delete static_cast<mandeye::LivoxClient*>(ptr);
}
