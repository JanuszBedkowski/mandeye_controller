#include "save_laz.h"
#include <iostream>
#include <laszip/laszip_api.h>
#include <tracy/Tracy.hpp>

nlohmann::json mandeye::LazStats::produceStatus() const
{
	nlohmann::json status;
	status["filename"] = m_filename;
	status["points_count"] = m_pointsCount;
	status["save_duration_sec1"] = m_saveDurationSec1;
	status["save_duration_sec2"] = m_saveDurationSec2;
	status["size_mb"] = m_sizeMb;
	status["decimation_step"] = m_decimationStep;
	return status;
}
std::optional<mandeye::LazStats> mandeye::saveLaz(const std::string& filename, LidarPointsBufferPtr buffer)
{
	ZoneScoped;
	TracyPlot("laz_buffer_points", (int64_t)buffer->size());

	mandeye::LazStats stats;
	stats.m_filename = filename;
	stats.m_pointsCount = buffer->size();
	constexpr float scale = 0.0001f; // one tenth of milimeter
	// find max
	double max_x{std::numeric_limits<double>::lowest()};
	double max_y{std::numeric_limits<double>::lowest()};
	double max_z{std::numeric_limits<double>::lowest()};

	double min_x{std::numeric_limits<double>::max()};
	double min_y{std::numeric_limits<double>::max()};
	double min_z{std::numeric_limits<double>::max()};

	{
		ZoneScopedN("find_bounds");
		for(auto& p : *buffer)
		{
			double x = p.x;
			double y = p.y;
			double z = p.z;

			max_x = std::max(max_x, x);
			max_y = std::max(max_y, y);
			max_z = std::max(max_z, z);

			min_x = std::min(min_x, x);
			min_y = std::min(min_y, y);
			min_z = std::min(min_z, z);
		}
		if(buffer->empty())
		{
			min_x = min_y = min_z = max_x = max_y = max_z = 0.0;
		}
	}

	std::cout << "processing: " << filename << "points " << buffer->size() << std::endl;

	laszip_POINTER laszip_writer;
	if(laszip_create(&laszip_writer))
	{
		fprintf(stderr, "DLL ERROR: creating laszip writer\n");
		return nullopt;
	}

	// get a pointer to the header of the writer so we can populate it

	laszip_header* header;

	if(laszip_get_header_pointer(laszip_writer, &header))
	{
		fprintf(stderr, "DLL ERROR: getting header pointer from laszip writer\n");
		return nullopt;
	}

	// populate the header

	// heuristically determine the decimation step
	int step = 1;
	if(buffer->size() > 4000000)
	{
		step = ceil((double)buffer->size() / 2000000.0);
	}
	if(step < 1)
	{
		step = 1;
	}

	int num_points = 0;
	// points by return in the header count the records written (after decimation); return number 0 (not known) is not counted
	laszip_U32 points_by_return[5] = {0, 0, 0, 0, 0};
	for(int i = 0; i < buffer->size(); i += step)
	{
		num_points++;
		const uint8_t r = buffer->at(i).return_number;
		if(r >= 1 && r <= 5)
		{
			points_by_return[r - 1]++;
		}
	}
	stats.m_decimationStep = step;

	header->file_source_ID = 4711;
	header->global_encoding = (1 << 0); // see LAS specification for details
	header->version_major = 1;
	header->version_minor = 2;
	//    header->file_creation_day = 120;
	//    header->file_creation_year = 2013;
	header->point_data_format = 1;
	header->point_data_record_length = 0;
	header->number_of_point_records = num_points; //buffer->size();
	for(int r = 0; r < 5; r++)
	{
		header->number_of_points_by_return[r] = points_by_return[r];
	}
	header->point_data_record_length = 28;
	header->x_scale_factor = scale;
	header->y_scale_factor = scale;
	header->z_scale_factor = scale;

	header->max_x = max_x;
	header->min_x = min_x;
	header->max_y = max_y;
	header->min_y = min_y;
	header->max_z = max_z;
	header->min_z = min_z;

	// optional: use the bounding box and the scale factor to create a "good" offset
	// open the writer
	laszip_BOOL compress = (strstr(filename.c_str(), ".laz") != 0);
	const auto start = std::chrono::high_resolution_clock::now();
	if(laszip_open_writer(laszip_writer, filename.c_str(), compress))
	{
		fprintf(stderr, "DLL ERROR: opening laszip writer for '%s'\n", filename.c_str());
		return nullopt;
	}

	fprintf(stderr, "writing file '%s' %scompressed\n", filename.c_str(), (compress ? "" : "un"));

	// get a pointer to the point of the writer that we will populate and write

	laszip_point* point;
	if(laszip_get_point_pointer(laszip_writer, &point))
	{
		fprintf(stderr, "DLL ERROR: getting point pointer from laszip writer\n");
		return nullopt;
	}

	laszip_I64 p_count = 0;
	laszip_F64 coordinates[3];

	{
		ZoneScopedN("write_points");
		//for(int i = 0; i < buffer->size(); i++)
		for(int i = 0; i < buffer->size(); i += step)
		{

			const auto& p = buffer->at(i);
			point->intensity = p.intensity;
			point->gps_time = p.timestamp * 1e-9;
			point->classification = p.tag;
			point->user_data = p.laser_id;
			// as reported by the lidar client; 0 of 0 when the lidar data does not tell
			point->return_number = p.return_number;
			point->number_of_returns = p.number_of_returns;
			p_count++;
			coordinates[0] = p.x;
			coordinates[1] = p.y;
			coordinates[2] = p.z;
			if(laszip_set_coordinates(laszip_writer, coordinates))
			{
				fprintf(stderr, "DLL ERROR: setting coordinates for point %lld\n", static_cast<long long>(p_count));
				return nullopt;
			}

			if(laszip_write_point(laszip_writer))
			{
				fprintf(stderr, "DLL ERROR: writing point %lld\n", static_cast<long long>(p_count));
				return nullopt;
			}
		}
	}

	if(laszip_get_point_count(laszip_writer, &p_count))
	{
		fprintf(stderr, "DLL ERROR: getting point count\n");
		return nullopt;
	}

	fprintf(stderr, "successfully written %lld points\n", static_cast<long long>(p_count));
	stats.m_pointsCount = p_count;
	// close the writer

	if(laszip_close_writer(laszip_writer))
	{
		fprintf(stderr, "DLL ERROR: closing laszip writer\n");
		return nullopt;
	}

	// destroy the writer

	if(laszip_destroy(laszip_writer))
	{
		fprintf(stderr, "DLL ERROR: destroying laszip writer\n");
		return nullopt;
	}

	std::cout << "exportLaz DONE" << std::endl;

	const auto end = std::chrono::high_resolution_clock::now();
	const std::chrono::duration<float> elapsed_seconds = end - start;
	stats.m_saveDurationSec1 = elapsed_seconds.count();

	if(std::filesystem::exists(filename))
	{
		std::uintmax_t size = std::filesystem::file_size(filename);
		stats.m_sizeMb = static_cast<float>(size) / (1024 * 1024);
		TracyPlot("laz_file_size_mb", (double)stats.m_sizeMb);
	}
	TracyPlot("laz_save_duration_sec", (double)stats.m_saveDurationSec1);

	return stats;
}