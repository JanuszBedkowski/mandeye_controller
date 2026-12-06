#pragma once
#include <cstdint>

namespace mandeye
{

//! Time of point `index` of a Livox SDK2 point cloud packet, in ns.
//! Livox Mid-360 protocol, 1.2.1.3.1-2: `timestamp` is the time of the first point, `time_interval`
//! (unit 0.1 us) is the time of the last point minus the time of the first point, and the
//! `dot_num` points are equally spaced, so they are `dot_num - 1` steps apart.
//! Integer arithmetic keeps whole nanoseconds; a double holding a Unix-epoch time in ns
//! (~1.8e18) has a resolution of 256 ns.
constexpr uint64_t livoxPointTimestampNs(uint64_t packetTimestampNs, uint32_t index, uint16_t timeInterval, uint16_t dotNum)
{
	if(dotNum < 2)
	{
		return packetTimestampNs;
	}
	const uint64_t firstToLastNs = static_cast<uint64_t>(timeInterval) * 100U;
	return packetTimestampNs + static_cast<uint64_t>(index) * firstToLastNs / (dotNum - 1U);
}

// Mid-360: time_interval 4750 (475 us), 96 points -> 5 us steps, last point 475 us after the first
static_assert(livoxPointTimestampNs(0, 0, 4750, 96) == 0, "first point at the packet timestamp");
static_assert(livoxPointTimestampNs(0, 1, 4750, 96) == 5000, "95 steps of 5 us");
static_assert(livoxPointTimestampNs(0, 95, 4750, 96) == 475000, "last point at timestamp + time_interval");
static_assert(livoxPointTimestampNs(1779265600850709000ULL, 95, 4750, 96) == 1779265600851184000ULL, "Unix-epoch timestamps keep whole nanoseconds");
static_assert(livoxPointTimestampNs(7, 0, 4750, 1) == 7, "a single point gets the packet timestamp");

} // namespace mandeye
