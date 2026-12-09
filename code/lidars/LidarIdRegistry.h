#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mandeye
{

//! Lidar ids written to the data (point user_data, imuId in imuNNNN.csv, rows of lidarNNNN.sn).
//! Until the first startRecording() a lidar id is the position of its serial number among all serial numbers
//! reported so far, sorted, as before. The first startRecording() fixes the ids until the program exits, because
//! all recordings of one program run share one chunk numbering (continuous scanning writes every start/stop cycle
//! to one directory). A lidar first reported after that gets the next free id and does not shift the ids of the
//! lidars that are already recording. lidarNNNN.sn, not the order of multi.sn in the status, maps ids to lidars.
//! Thread safe; no other lock is taken while the internal mutex is held.
class LidarIdRegistry
{
public:
	//! Id of data from a handle that has not been reported yet
	static constexpr uint16_t kUnknownId = 255;

	//! Registers a lidar reported by the SDK (the handle is the IPv4 address of the lidar).
	//! @return true if the serial number is first seen after the first startRecording()
	bool add(uint32_t handle, const std::string& serialNumber)
	{
		std::lock_guard<std::mutex> lck(m_mutex);
		m_handleToSerialNumber[handle] = serialNumber;
		if(m_serialNumberToId.count(serialNumber) > 0)
		{
			return false; // known serial number, e.g. the same lidar under another IP address
		}
		if(!m_fixed)
		{
			m_serialNumberToId[serialNumber] = 0;
			uint16_t id = 0;
			for(auto& entry : m_serialNumberToId)
			{
				entry.second = id++; // std::map is sorted by serial number
			}
			return false;
		}
		// ids are 0 .. size - 1, so size is the next free id
		const auto nextFreeId = static_cast<uint16_t>(m_serialNumberToId.size());
		m_serialNumberToId[serialNumber] = nextFreeId;
		m_addedLate.push_back(serialNumber);
		return true;
	}

	//! Called on every start of recording; only the first call fixes the ids.
	void startRecording()
	{
		std::lock_guard<std::mutex> lck(m_mutex);
		m_fixed = true;
	}

	//! @return the lidar id of the handle, kUnknownId if the handle has not been reported
	uint16_t id(uint32_t handle) const
	{
		std::lock_guard<std::mutex> lck(m_mutex);
		const auto it = m_handleToSerialNumber.find(handle);
		if(it == m_handleToSerialNumber.end())
		{
			return kUnknownId;
		}
		return m_serialNumberToId.at(it->second);
	}

	//! @return serial numbers first seen after the first startRecording(), in order of reporting
	std::vector<std::string> addedLate() const
	{
		std::lock_guard<std::mutex> lck(m_mutex);
		return m_addedLate;
	}

private:
	mutable std::mutex m_mutex;
	bool m_fixed{false};
	std::unordered_map<uint32_t, std::string> m_handleToSerialNumber;
	std::map<std::string, uint16_t> m_serialNumberToId;
	std::vector<std::string> m_addedLate;
};

} // namespace mandeye
