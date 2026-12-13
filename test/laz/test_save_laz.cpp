// Writes LidarPoint buffers with saveLaz (.laz and .las) into OUTDIR and reads them back with LASzip:
// every record keeps the return number and number of returns the lidar client set, and the header's
// number of points by return counts the records written (after decimation). The decimation step each
// case expects is written in the test, not taken from what saveLaz reports, so a change that stops or
// moves the thinning fails here.
//   test_save_laz OUTDIR
#include "save_laz.h"

#include <laszip/laszip_api.h>

#include <array>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using mandeye::LidarPoint;
using mandeye::LidarPointsBuffer;
using mandeye::LidarPointsBufferPtr;

namespace
{
int failures = 0;

void expect(bool ok, const std::string& what)
{
	std::cout << (ok ? "ok   " : "FAIL ") << what << std::endl;
	if(!ok)
	{
		failures++;
	}
}

struct Echo
{
	uint8_t number;
	uint8_t of;
};

LidarPoint makePoint(size_t i, Echo echo)
{
	const uint64_t t0 = 1772284800000000000ull; // 2026-02-28 in ns
	LidarPoint p;
	p.x = float(int(i % 2001) - 1000) / 100.0f;
	p.y = float(int((i * 7) % 2001) - 1000) / 100.0f;
	p.z = float(int((i * 13) % 601) - 300) / 100.0f;
	p.intensity = float(i % 256);
	p.tag = uint8_t(i % 4);
	p.timestamp = t0 + i * 4167;
	p.laser_id = uint16_t(i % 3);
	p.return_number = echo.number;
	p.number_of_returns = echo.of;
	return p;
}

struct ReadBack
{
	bool ok{false};
	std::array<laszip_U32, 5> byReturn{};
	std::vector<Echo> echoes;
};

ReadBack readBack(const std::string& path)
{
	ReadBack rb;
	laszip_POINTER reader = nullptr;
	laszip_BOOL compressed = 0;
	if(laszip_create(&reader) || laszip_open_reader(reader, path.c_str(), &compressed))
	{
		return rb;
	}
	laszip_header* header = nullptr;
	laszip_point* point = nullptr;
	if(laszip_get_header_pointer(reader, &header) || laszip_get_point_pointer(reader, &point))
	{
		return rb;
	}
	for(int r = 0; r < 5; r++)
	{
		rb.byReturn[r] = header->number_of_points_by_return[r];
	}
	for(laszip_U32 i = 0; i < header->number_of_point_records; i++)
	{
		if(laszip_read_point(reader))
		{
			return rb;
		}
		rb.echoes.push_back({point->return_number, point->number_of_returns});
	}
	rb.ok = !laszip_close_reader(reader) && !laszip_destroy(reader);
	return rb;
}

// Writes the buffer as .laz and .las and checks both against the points saveLaz is expected to keep:
// every step-th one.
void checkCase(const std::filesystem::path& dir, const std::string& name, const std::vector<Echo>& echoes, int step)
{
	auto buffer = std::make_shared<LidarPointsBuffer>();
	for(size_t i = 0; i < echoes.size(); i++)
	{
		buffer->push_back(makePoint(i, echoes[i]));
	}
	for(const char* ext : {".laz", ".las"})
	{
		const std::string path = (dir / (name + ext)).string();
		const auto stats = mandeye::saveLaz(path, buffer);
		expect(stats.has_value() && stats->m_decimationStep == step, name + ext + ": written with decimation step " + std::to_string(step));
		if(!stats)
		{
			continue;
		}
		std::vector<Echo> kept;
		std::array<laszip_U32, 5> byReturn{};
		for(size_t i = 0; i < echoes.size(); i += step)
		{
			kept.push_back(echoes[i]);
			if(echoes[i].number >= 1 && echoes[i].number <= 5)
			{
				byReturn[echoes[i].number - 1]++;
			}
		}
		const ReadBack rb = readBack(path);
		expect(rb.ok && rb.echoes.size() == kept.size(), name + ext + ": " + std::to_string(kept.size()) + " records read back");
		bool same = rb.echoes.size() == kept.size();
		for(size_t i = 0; same && i < kept.size(); i++)
		{
			same = rb.echoes[i].number == kept[i].number && rb.echoes[i].of == kept[i].of;
		}
		expect(same, name + ext + ": return number and number of returns of every record as set by the client");
		std::string counts;
		for(auto c : rb.byReturn)
		{
			counts += " " + std::to_string(c);
		}
		expect(rb.byReturn == byReturn, name + ext + ": header points by return [" + counts + " ] = records written");
	}
}
} // namespace

int main(int argc, char** argv)
{
	if(argc != 2)
	{
		std::cerr << "usage: test_save_laz OUTDIR" << std::endl;
		return 2;
	}
	const std::filesystem::path dir = argv[1];
	std::filesystem::create_directories(dir);

	// Livox Mid-360: one echo per pulse, every point 1 of 1
	checkCase(dir, "single_echo", std::vector<Echo>(1000, Echo{1, 1}), 1);
	// one pulse with two echoes (nearer = 1, farther = 2), then a pulse with one echo
	checkCase(dir, "two_echoes", {{1, 2}, {2, 2}, {1, 1}}, 1);
	// a lidar client that cannot tell the echo leaves 0 of 0, not counted in the header
	checkCase(dir, "unknown", {{0, 0}, {0, 0}, {1, 1}}, 1);
	// > 4 million points: saveLaz keeps every 3rd one (1500001 of 4500001), the header counts only those
	std::vector<Echo> many;
	for(size_t i = 0; i < 4500001; i++)
	{
		many.push_back(i % 5 == 4 ? Echo{1, 1} : (i % 2 ? Echo{2, 2} : Echo{1, 2}));
	}
	checkCase(dir, "decimated", many, 3);

	std::cout << (failures ? "FAILED" : "ALL OK") << std::endl;
	return failures ? 1 : 0;
}
