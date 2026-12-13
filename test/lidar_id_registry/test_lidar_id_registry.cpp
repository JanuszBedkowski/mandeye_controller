// Checks the Livox lidar ids of LidarIdRegistry next to the numbering before it ("base": position of the serial
// number among all serial numbers reported since the program start, LivoxClient::handleToLidarId before the change).
// Serial numbers ...0018 and ...0456 are the two lidars of a Mandeye recording; handles are IPv4 addresses as in
// Livox SDK2. Case names W0-W6 label the order in which the lidars are reported to the program; W2 (a late lidar
// within the first chunk) gives the same ids as W1 and is not repeated.
#include "lidars/LidarIdRegistry.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
using mandeye::LidarIdRegistry;

//! Lidar ids before LidarIdRegistry: position of the serial number in the sorted set of all serial numbers reported so far
class BaseIds
{
public:
	void add(uint32_t handle, const std::string& serialNumber)
	{
		m_handleToSerialNumber[handle] = serialNumber;
		m_serialNumbers.insert(serialNumber);
	}

	uint16_t id(uint32_t handle) const
	{
		auto it = m_handleToSerialNumber.find(handle);
		if(it != m_handleToSerialNumber.end())
		{
			return static_cast<uint16_t>(std::distance(m_serialNumbers.begin(), m_serialNumbers.find(it->second)));
		}
		return 255;
	}

private:
	std::unordered_map<uint32_t, std::string> m_handleToSerialNumber;
	std::set<std::string> m_serialNumbers;
};

//! Both numberings fed with the same events, and the reported lidars as in LivoxClient::m_LivoxLidarInfo
struct Device
{
	BaseIds base;
	LidarIdRegistry fixed;
	std::unordered_map<uint32_t, std::string> lidarInfo;

	//! @return true if LidarIdRegistry reports a late lidar
	bool report(uint32_t handle, const std::string& serialNumber)
	{
		lidarInfo[handle] = serialNumber;
		base.add(handle, serialNumber);
		return fixed.add(handle, serialNumber);
	}
};

//! Rows of lidarNNNN.sn as LivoxClient::getSerialNumberToLidarIdMapping() and saveLidarList() write them, in file order
template <typename Ids>
std::string snRows(const Ids& ids, const std::unordered_map<uint32_t, std::string>& lidarInfo)
{
	std::unordered_map<uint32_t, std::string> mapping;
	for(const auto& [handle, serialNumber] : lidarInfo)
	{
		mapping[ids.id(handle)] = serialNumber;
	}
	std::ostringstream rows;
	for(const auto& [id, serialNumber] : mapping)
	{
		rows << id << " " << serialNumber << "; ";
	}
	return rows.str();
}

template <typename Ids>
std::map<uint32_t, std::string> snMap(const Ids& ids, const std::unordered_map<uint32_t, std::string>& lidarInfo)
{
	std::map<uint32_t, std::string> mapping;
	for(const auto& [handle, serialNumber] : lidarInfo)
	{
		mapping[ids.id(handle)] = serialNumber;
	}
	return mapping;
}

constexpr uint32_t ipv4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	return a | (b << 8) | (c << 16) | (d << 24);
}

const std::string kSn0018 = "47MDN1E0030018";
const std::string kSn0456 = "47MDN1E0030456";
const std::string kSn0001 = "47MDN1E0030001"; // a hypothetical third lidar, smaller than both
constexpr uint32_t kIp0018 = ipv4(192, 168, 1, 150);
constexpr uint32_t kIp0456 = ipv4(192, 168, 1, 151);
constexpr uint32_t kIp0456b = ipv4(192, 168, 1, 152); // ...0456 under another IP address
constexpr uint32_t kIp0001 = ipv4(192, 168, 1, 153);

int failures = 0;

void check(bool ok, const std::string& what)
{
	std::cout << (ok ? "OK   " : "FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

std::string ids(const Device& device, const std::vector<std::pair<uint32_t, std::string>>& lidars)
{
	std::ostringstream out;
	for(const char* name : {"base", "fixed"})
	{
		out << "  " << name << ":";
		for(const auto& [handle, serialNumber] : lidars)
		{
			const uint16_t id = std::string(name) == "base" ? device.base.id(handle) : device.fixed.id(handle);
			out << " ..." << serialNumber.substr(serialNumber.size() - 4) << "=" << id;
		}
	}
	return out.str();
}

void w0BothBeforeStart()
{
	Device d;
	d.report(kIp0018, kSn0018);
	d.report(kIp0456, kSn0456);
	d.fixed.startRecording();
	std::cout << "W0 both lidars reported before the first start" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}}) << std::endl;
	check(d.fixed.id(kIp0018) == 0 && d.fixed.id(kIp0456) == 1, "W0 ids: ...0018 = 0, ...0456 = 1");
	check(d.fixed.id(kIp0018) == d.base.id(kIp0018) && d.fixed.id(kIp0456) == d.base.id(kIp0456), "W0 ids = base");
	check(snRows(d.fixed, d.lidarInfo) == snRows(d.base, d.lidarInfo), "W0 .sn rows and their order = base: " + snRows(d.fixed, d.lidarInfo));
	check(d.fixed.addedLate().empty(), "W0 no late lidar, so no multi.added_late in the status");
	d.fixed.startRecording();
	check(d.fixed.id(kIp0018) == 0 && d.fixed.id(kIp0456) == 1, "W0 second start: ids unchanged");
}

void w0ReversedReportingOrder()
{
	Device d;
	d.report(kIp0456, kSn0456);
	d.report(kIp0018, kSn0018);
	d.fixed.startRecording();
	std::cout << "W0 both lidars reported before the first start, larger serial number first" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}})
			  << std::endl;
	check(d.fixed.id(kIp0018) == 0 && d.fixed.id(kIp0456) == 1, "W0 reversed order: ids by serial number, ...0018 = 0, ...0456 = 1");
	check(d.fixed.id(kIp0018) == d.base.id(kIp0018) && d.fixed.id(kIp0456) == d.base.id(kIp0456), "W0 reversed order: ids = base");
	check(snRows(d.fixed, d.lidarInfo) == snRows(d.base, d.lidarInfo), "W0 reversed order: .sn rows and their order = base");
	check(d.fixed.addedLate().empty(), "W0 reversed order: no multi.added_late");
}

void w1LateSmallerSerialNumber()
{
	Device d;
	d.report(kIp0456, kSn0456);
	d.fixed.startRecording();
	check(d.fixed.id(kIp0456) == 0 && d.base.id(kIp0456) == 0, "W1 before ...0018 is reported: ...0456 = 0 (base and fixed)");
	check(d.fixed.id(kIp0018) == LidarIdRegistry::kUnknownId && d.base.id(kIp0018) == 255, "W1 ...0018 not reported yet: 255");
	const bool late = d.report(kIp0018, kSn0018);
	std::cout << "W1 ...0018 reported after the first start" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}}) << std::endl;
	check(d.base.id(kIp0456) == 1 && d.base.id(kIp0018) == 0, "W1 base: ...0456 shifted from 0 to 1 and ...0018 took 0");
	check(late, "W1 ...0018 is a late lidar");
	check(d.fixed.id(kIp0456) == 0 && d.fixed.id(kIp0018) == 1, "W1 fixed: ...0456 keeps 0, ...0018 gets the next free id 1");
	const std::map<uint32_t, std::string> expected{{0, kSn0456}, {1, kSn0018}};
	check(snMap(d.fixed, d.lidarInfo) == expected, "W1 .sn: 0 ...0456, 1 ...0018 (" + snRows(d.fixed, d.lidarInfo) + ")");
	check(d.fixed.addedLate() == std::vector<std::string>{kSn0018}, "W1 multi.added_late = [...0018]");
	d.fixed.startRecording();
	check(d.fixed.id(kIp0456) == 0 && d.fixed.id(kIp0018) == 1, "W1 second start (stop/start, same directory): ids unchanged");
}

void w3LateLargerSerialNumber()
{
	Device d;
	d.report(kIp0018, kSn0018);
	d.fixed.startRecording();
	const bool late = d.report(kIp0456, kSn0456);
	std::cout << "W3 ...0456 reported after the first start" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}}) << std::endl;
	check(d.fixed.id(kIp0018) == 0 && d.fixed.id(kIp0456) == 1, "W3 fixed: ...0018 = 0, ...0456 = 1");
	check(d.fixed.id(kIp0018) == d.base.id(kIp0018) && d.fixed.id(kIp0456) == d.base.id(kIp0456), "W3 ids = base (no shift)");
	check(late && d.fixed.addedLate() == std::vector<std::string>{kSn0456}, "W3 ...0456 is a late lidar, multi.added_late = [...0456]");
}

void w4SameLidarAgain()
{
	Device d;
	d.report(kIp0018, kSn0018);
	d.report(kIp0456, kSn0456);
	d.report(kIp0456b, kSn0456);
	check(d.fixed.id(kIp0456b) == 1 && d.base.id(kIp0456b) == 1, "W4 ...0456 under another IP before the start: the same id 1");
	d.fixed.startRecording();
	const bool lateSameHandle = d.report(kIp0456, kSn0456);
	const bool lateOtherIp = d.report(kIp0456b, kSn0456);
	std::cout << "W4 ...0456 reported again" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}, {kIp0456b, kSn0456}}) << std::endl;
	check(!lateSameHandle && !lateOtherIp, "W4 a known serial number is not a late lidar");
	check(d.fixed.id(kIp0018) == 0 && d.fixed.id(kIp0456) == 1 && d.fixed.id(kIp0456b) == 1, "W4 fixed ids unchanged, the same id under both IPs");
	check(d.fixed.addedLate().empty(), "W4 no multi.added_late");
	check(snRows(d.fixed, d.lidarInfo) == snRows(d.base, d.lidarInfo), "W4 .sn rows = base: " + snRows(d.fixed, d.lidarInfo));
}

void w5ThirdLidarLate()
{
	Device d;
	d.report(kIp0018, kSn0018);
	d.report(kIp0456, kSn0456);
	d.fixed.startRecording();
	d.report(kIp0001, kSn0001);
	std::cout << "W5 a third lidar with the smallest serial number reported after the first start"
			  << ids(d, {{kIp0001, kSn0001}, {kIp0018, kSn0018}, {kIp0456, kSn0456}}) << std::endl;
	check(d.base.id(kIp0001) == 0 && d.base.id(kIp0018) == 1 && d.base.id(kIp0456) == 2, "W5 base: both recording lidars shifted");
	check(d.fixed.id(kIp0018) == 0 && d.fixed.id(kIp0456) == 1 && d.fixed.id(kIp0001) == 2, "W5 fixed: 0 and 1 kept, the new lidar gets 2");
}

void w6LateBetweenCycles()
{
	Device d;
	d.report(kIp0456, kSn0456);
	d.fixed.startRecording(); // cycle 1
	// stop; ...0018 comes up while the device waits; start of cycle 2 writes to the same directory
	d.report(kIp0018, kSn0018);
	d.fixed.startRecording();
	std::cout << "W6 ...0018 reported between two start/stop cycles" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}}) << std::endl;
	check(d.base.id(kIp0456) == 1, "W6 base: ...0456 has 0 in cycle 1 and 1 in cycle 2");
	check(d.fixed.id(kIp0456) == 0 && d.fixed.id(kIp0018) == 1, "W6 fixed: ...0456 keeps 0, ...0018 gets the next free id 1");
	check(d.fixed.addedLate() == std::vector<std::string>{kSn0018}, "W6 multi.added_late = [...0018]");
}

void noLidarAtStart()
{
	Device d;
	d.fixed.startRecording();
	d.report(kIp0456, kSn0456);
	d.report(kIp0018, kSn0018);
	std::cout << "No lidar reported at the first start" << ids(d, {{kIp0018, kSn0018}, {kIp0456, kSn0456}}) << std::endl;
	check(d.fixed.id(kIp0456) == 0 && d.fixed.id(kIp0018) == 1, "no lidar at start: ids in order of reporting");
	check(d.fixed.addedLate() == std::vector<std::string>{kSn0456, kSn0018}, "no lidar at start: multi.added_late lists both");
}

void unknownHandle()
{
	Device d;
	d.report(kIp0018, kSn0018);
	d.fixed.startRecording();
	check(d.fixed.id(ipv4(10, 0, 0, 1)) == 255 && d.base.id(ipv4(10, 0, 0, 1)) == 255, "unknown handle: 255 (base and fixed)");
}

void reportWhileReading()
{
	// Lidars reported in the SDK command thread while the data thread reads ids. Every late serial number is smaller
	// than ...0456, so the base numbering would shift it each time. Build with -fsanitize=thread to see data races.
	constexpr int kLateLidars = 200;
	LidarIdRegistry ids;
	ids.add(kIp0456, kSn0456);
	ids.startRecording();
	std::atomic<bool> readerRunning{false};
	std::atomic<bool> done{false};
	std::atomic<long> reads{0};
	std::atomic<long> wrongIds{0};
	std::thread reader([&] {
		while(!done.load())
		{
			if(ids.id(kIp0456) != 0)
			{
				wrongIds++;
			}
			reads++;
			readerRunning.store(true);
		}
	});
	while(!readerRunning.load())
	{
		std::this_thread::yield();
	}
	for(int i = 0; i < kLateLidars; i++)
	{
		ids.add(ipv4(10, 0, 1, static_cast<uint32_t>(i)), "47MDN1E00200" + std::to_string(100 + i));
	}
	done.store(true);
	reader.join();
	const bool lateIdsInOrder = ids.id(ipv4(10, 0, 1, 0)) == 1 && ids.id(ipv4(10, 0, 1, kLateLidars - 1)) == kLateLidars;
	check(wrongIds.load() == 0 && lateIdsInOrder && ids.addedLate().size() == static_cast<size_t>(kLateLidars),
		  "200 late lidars reported while ids are read (" + std::to_string(reads.load()) + " reads): ...0456 stays 0");
}

} // namespace

int main()
{
	w0BothBeforeStart();
	w0ReversedReportingOrder();
	w1LateSmallerSerialNumber();
	w3LateLargerSerialNumber();
	w4SameLidarAgain();
	w5ThirdLidarLate();
	w6LateBetweenCycles();
	noLidarAtStart();
	unknownHandle();
	reportWhileReading();
	std::cout << (failures == 0 ? "ALL OK" : std::to_string(failures) + " FAILED") << std::endl;
	return failures == 0 ? 0 : 1;
}
