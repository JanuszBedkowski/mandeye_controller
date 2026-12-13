#include "FileSystemClient.h"
#include "lidars/dummy/ButterLidar.h"
#include "save_laz.h"
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <laszip/laszip_api.h>
#include <set>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

void checkLaz(const fs::path& path, const mandeye::LidarPointsBuffer& points)
{
	laszip_POINTER reader;
	laszip_BOOL compressed;
	laszip_header* header;
	laszip_point* point;
	assert(laszip_create(&reader) == 0);
	assert(laszip_open_reader(reader, path.c_str(), &compressed) == 0 && compressed);
	assert(laszip_get_header_pointer(reader, &header) == 0);
	assert(header->number_of_point_records == points.size());
	assert(laszip_get_point_pointer(reader, &point) == 0);
	for(const auto& expected : points)
	{
		assert(laszip_read_point(reader) == 0);
		assert(point->intensity == expected.intensity);
		double xyz[3];
		assert(laszip_get_coordinates(reader, xyz) == 0);
		assert(std::abs(xyz[0] - expected.x) < 0.0001);
		assert(std::abs(xyz[1] - expected.y) < 0.0001);
		assert(std::abs(xyz[2] - expected.z) < 0.0001);
	}
	assert(laszip_close_reader(reader) == 0);
	assert(laszip_destroy(reader) == 0);
}

void recordingChunks(const fs::path& root)
{
	std::set<std::string> directories;
	for(int session = 0; session < 2; ++session)
	{
		mandeye::FileSystemClient files(root.string());
		std::string stop, continuous;
		int id;
		assert(files.CreateDirectoryForStopScans(stop, id));
		assert(files.CreateDirectoryForContinousScanning(continuous, id));
		assert(fs::is_directory(stop) && fs::is_directory(continuous));
		assert(directories.insert(stop).second);
		assert(directories.insert(continuous).second);

		auto points = std::make_shared<mandeye::LidarPointsBuffer>();
		for(int chunk = 0; chunk < 3; ++chunk)
		{
			if(chunk > 0)
				points->push_back({static_cast<float>(chunk), -2.f, 3.f, 37.f + chunk});
			const auto path = fs::path(continuous) / (std::to_string(chunk) + ".laz");
			const auto stats = mandeye::saveLaz(path.string(), points);
			assert(stats && stats->m_pointsCount == points->size());
			checkLaz(path, *points);
		}
	}
}

void recordWithButterLidar(mandeye::ButterLidar& lidar)
{
	assert(lidar.startListener("127.0.0.1"));
	assert(!lidar.startListener("127.0.0.1"));
	lidar.startLog();
	const auto deadline = std::chrono::steady_clock::now() + 3s;
	for(;;)
	{
		std::this_thread::sleep_for(50ms);
		auto [points, imu] = lidar.retrieveData();
		assert(points && imu && points->size() == imu->size());
		if(!points->empty())
			break;
		assert(std::chrono::steady_clock::now() < deadline && "No ButterLidar samples");
	}
	lidar.stopLog();
}

int main(int argc, char** argv)
{
	assert(argc == 2);
	const std::string scenario = argv[1];
	if(scenario == "butter")
	{
		mandeye::ButterLidar lidar;
		recordWithButterLidar(lidar);
		lidar.stopListener();
		lidar.stopListener();
		recordWithButterLidar(lidar); // Let the destructor stop the second listener.
		return 0;
	}

	char root[] = "recording-XXXXXX";
	if(!mkdtemp(root))
		return 1;
	if(scenario == "missing")
	{
		const auto path = fs::path(root) / "missing" / "scan.laz";
		assert(!mandeye::saveLaz(path.string(), std::make_shared<mandeye::LidarPointsBuffer>(1)));
		assert(!fs::exists(path));
	}
	else
	{
		assert(scenario == "chunks");
		recordingChunks(root);
	}
	fs::remove_all(root);
}
