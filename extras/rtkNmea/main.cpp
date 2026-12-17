#include "../utils/ExtrasUtils.h"
#include "gnss.h"
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <pistache/endpoint.h>

static const std::unordered_map<int, LibSerial::BaudRate> baud_map = {
	{50, LibSerial::BaudRate::BAUD_50},			  {75, LibSerial::BaudRate::BAUD_75},			{110, LibSerial::BaudRate::BAUD_110},
	{134, LibSerial::BaudRate::BAUD_134},		  {150, LibSerial::BaudRate::BAUD_150},			{200, LibSerial::BaudRate::BAUD_200},
	{300, LibSerial::BaudRate::BAUD_300},		  {600, LibSerial::BaudRate::BAUD_600},			{1200, LibSerial::BaudRate::BAUD_1200},
	{1800, LibSerial::BaudRate::BAUD_1800},		  {2400, LibSerial::BaudRate::BAUD_2400},		{4800, LibSerial::BaudRate::BAUD_4800},
	{9600, LibSerial::BaudRate::BAUD_9600},		  {19200, LibSerial::BaudRate::BAUD_19200},		{38400, LibSerial::BaudRate::BAUD_38400},
	{57600, LibSerial::BaudRate::BAUD_57600},	  {115200, LibSerial::BaudRate::BAUD_115200},	{230400, LibSerial::BaudRate::BAUD_230400},
	{460800, LibSerial::BaudRate::BAUD_460800},	  {500000, LibSerial::BaudRate::BAUD_500000},	{576000, LibSerial::BaudRate::BAUD_576000},
	{921600, LibSerial::BaudRate::BAUD_921600},	  {1000000, LibSerial::BaudRate::BAUD_1000000}, {1152000, LibSerial::BaudRate::BAUD_1152000},
	{1500000, LibSerial::BaudRate::BAUD_1500000}, {2000000, LibSerial::BaudRate::BAUD_2000000}, {2500000, LibSerial::BaudRate::BAUD_2500000},
	{3000000, LibSerial::BaudRate::BAUD_3000000}, {3500000, LibSerial::BaudRate::BAUD_3500000}, {4000000, LibSerial::BaudRate::BAUD_4000000},
};

std::optional<LibSerial::BaudRate> baudrate_to_constant(int baud)
{
	if(auto it = baud_map.find(baud); it != baud_map.end())
		return it->second;
	return std::nullopt;
}
namespace global
{
mandeye::GNSSClient gnssClient;
std::string ntripHost;
int ntripPort = 0;
std::string ntripMountPoint;
std::string ntripUser;
std::string ntripPassword;
std::string uartPort = "/dev/ublox";
int fileLengthMs = 20000; // 20 seconds
int uartBaudRate = 115200;
std::string directoryName = "EXTRA_GNSS";
mandeye::extras::StatusReporter* status = nullptr; // health reports to the controller, owned by main()
} // namespace global

namespace state
{
std::mutex stateMutex;
std::string modeName;
double timestamp;
std::string continuousScanTarget;
} // namespace state
void clientThread()
{
	mandeye::extras::startZeroMQListener([](const nlohmann::json& j) {
		std::lock_guard<std::mutex> lck(state::stateMutex);
		if(j.contains(mandeye::extras::keys::TIME))
		{
			state::timestamp = j[mandeye::extras::keys::TIME].get<double>();
			global::gnssClient.setLaserTimestamp(state::timestamp);
		}
		if(j.contains(mandeye::extras::keys::MODE))
		{
			state::modeName = j[mandeye::extras::keys::MODE].get<std::string>();
		}
		if(j.contains(mandeye::extras::keys::CONTINUOUS_SCAN_DIRECTORY))
		{
			state::continuousScanTarget = j[mandeye::extras::keys::CONTINUOUS_SCAN_DIRECTORY].get<std::string>();
		}
	});
}
//! Once per second reports the receiver's health to the controller (extras.services.extra_gnss in /json/status).
//! Healthy = valid NMEA lines are arriving and the last GGA has a fix. The service is optional by default,
//! so a failure is shown but does not stop the per-chunk beep.
void statusThread()
{
	static const char* fixNames[] = {"no fix", "GPS", "DGPS", "PPS", "RTK fixed", "RTK float", "dead reckoning", "manual", "simulation"};
	uint64_t lastMessages = 0;
	uint64_t lastRtcm = 0;
	while(true)
	{
		std::this_thread::sleep_for(std::chrono::seconds(1));
		const auto gnss = global::gnssClient.produceStatus();
		const uint64_t messages = gnss["message_count"].get<uint64_t>();
		const uint64_t rtcm = gnss["ntrip_client"]["number_of_rtcm3_messages"].get<uint64_t>();
		const uint64_t nmeaPerS = messages - lastMessages;
		const uint64_t rtcmPerS = rtcm - lastRtcm;
		lastMessages = messages;
		lastRtcm = rtcm;

		const int fix = gnss["gga"]["fix_quality"].get<int>();
		const bool ntrip = !global::ntripHost.empty() && !global::ntripMountPoint.empty();

		nlohmann::json data;
		data["nmea_per_s"] = nmeaPerS;
		data["fix_quality"] = fix;
		data["satellites_tracked"] = gnss["gga"]["satellites_tracked"];
		data["hdop"] = gnss["gga"]["hdop"];
		data["latitude"] = gnss["gga"]["latitude"];
		data["longitude"] = gnss["gga"]["longitude"];
		data["altitude"] = gnss["gga"]["altitude"];
		data["dgps_age"] = gnss["gga"]["dgps_age"];
		data["ntrip_configured"] = ntrip;
		data["rtcm_chunks_per_s"] = rtcmPerS;
		{
			std::lock_guard<std::mutex> lck(state::stateMutex);
			data["mode"] = state::modeName;
		}

		std::string msg;
		bool ok = false;
		if(nmeaPerS == 0)
		{
			msg = "no NMEA from " + global::uartPort;
		}
		else
		{
			const std::string fixName = (fix >= 0 && fix < int(std::size(fixNames))) ? fixNames[fix] : "fix " + std::to_string(fix);
			msg = fixName + ", " + gnss["gga"]["satellites_tracked"].dump() + " sats, " + std::to_string(nmeaPerS) + " NMEA/s";
			if(ntrip)
			{
				msg += ", RTCM " + std::to_string(rtcmPerS) + "/s";
			}
			ok = fix > 0;
		}
		global::status->report(ok, msg, data);
	}
}

using namespace Pistache;
struct HelloHandler : public Http::Handler
{
	HTTP_PROTOTYPE(HelloHandler)

	void onRequest(const Http::Request& request, Http::ResponseWriter writer) override
	{
		auto setCors = [&](Http::ResponseWriter& w) {
			w.headers().add<Http::Header::AccessControlAllowOrigin>("*");
			w.headers().add<Http::Header::AccessControlAllowMethods>("GET,POST,OPTIONS");
			w.headers().add<Http::Header::AccessControlAllowHeaders>("Content-Type");
		};

		setCors(writer);

		auto status = global::gnssClient.produceStatus();
		{
			std::lock_guard<std::mutex> lck(state::stateMutex);
			status["timestamp"] = state::timestamp;
			status["mode"] = state::modeName;
			status["continuousScanDirectory"] = state::continuousScanTarget;
			status["ntripHost"] = global::ntripHost;
			status["ntripPort"] = global::ntripPort;
			status["ntripMountPoint"] = global::ntripMountPoint;
			status["ntripUser"] = global::ntripUser;
			status["global::fileLengthMs"] = global::fileLengthMs;
		}

		writer.send(Http::Code::Ok, status.dump(4), MIME(Application, Json));
		return;
	}
};

nlohmann::json getConfig(const std::string& configPath)
{
	if(!std::filesystem::exists(configPath))
	{
		std::cerr << "Config file does not exist" << std::endl;
		return nlohmann::json();
	}
	nlohmann::json configJson;
	std::ifstream configFile(configPath);
	if(configFile.is_open())
	{
		try
		{
			configFile >> configJson;
		}
		catch(nlohmann::json::parse_error& e)
		{
			std::cerr << "Error parsing config file: " << e.what() << std::endl;
			return nlohmann::json();
		}
		configFile.close();
		return configJson;
	}
	else
	{
		std::cerr << "Failed to open config file at " << configPath << std::endl;
		return nlohmann::json();
	}
	return nlohmann::json();
}

void NMEACallback(const std::string& nmea)
{
	namespace fs = std::filesystem;
	static auto lastTime = std::chrono::steady_clock::now();
	static std::string buffer;
	const auto now = std::chrono::steady_clock::now();
	const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTime);
	static std::string lastMode = "";

	// get current mode
	std::string mode;
	std::string continousScanTarget;
	{
		std::lock_guard<std::mutex> lck(state::stateMutex);
		continousScanTarget = state::continuousScanTarget;
		mode = state::modeName;
	}

	if(lastMode != mode && mode == mandeye::extras::keys::MODE_SCANNING)
	{
		lastTime = std::chrono::steady_clock::now();
	}
	lastMode = mode;
	//
	if(mode == mandeye::extras::keys::MODE_SCANNING)
	{
		buffer.append(nmea);
	}

	if(duration.count() > global::fileLengthMs || mode == mandeye::extras::keys::MODE_STOPPING)
	{
		if(!buffer.empty())
		{

			// construct path
			const fs::path directory = fs::path(continousScanTarget) / global::directoryName;
			// mkdir -p
			std::filesystem::create_directories(directory);

			const auto start = std::chrono::high_resolution_clock::now();

			const auto filename = directory.string() + "/" + "extra_gnss" + std::to_string(start.time_since_epoch().count()) + ".nmea";

			std::ofstream file(filename);
			file << buffer;
			file.close();
			std::cout << "Saved file " << filename << std::endl;
			buffer.clear();
			lastTime = std::chrono::steady_clock::now();
		}
	}
}

int main(int argc, char** argv)
{
	std::cout << "Starting" << std::endl;

	int portNo = 8090;

	// load from usb

	std::string configPath = mandeye::extras::getEnvString("EXTRA_GNSS_CONFIG_PATH", "/media/usb/config_extra_gps.json");
	std::cout << "Loading configuration from usb : " << configPath << std::endl;
	global::directoryName = mandeye::extras::getEnvString("EXTRA_GNSS_DIRECTORY_NAME", "EXTRA_GNSS");
	global::uartPort = mandeye::extras::getEnvString("EXTRA_GNSS_UART_PORT", "/dev/ublox");
	global::uartBaudRate = std::stoi(mandeye::extras::getEnvString("EXTRA_GNSS_UART_BAUD_RATE", "115200"));
	// optional by default: a GNSS failure is reported but does not stop the per-chunk beep
	const bool required = mandeye::extras::getEnvString("EXTRA_GNSS_REQUIRED", "0") == "1";
	mandeye::extras::StatusReporter status("extra_gnss", std::chrono::seconds(1), std::chrono::seconds(5), !required);
	global::status = &status;
	nlohmann::json configJson;

	bool configOk = false;
	try
	{
		configJson = getConfig(configPath);
		if(configJson.is_object() && !configJson.empty())
		{
			std::cout << "Loaded configuration" << std::endl;
			std::cout << configJson.dump(4) << std::endl;
			global::ntripHost = configJson["ntrip"]["host"];
			global::ntripPort = configJson["ntrip"]["port"];
			global::ntripMountPoint = configJson["ntrip"]["mount_point"];
			global::ntripUser = configJson["ntrip"]["user_name"];
			global::ntripPassword = configJson["ntrip"]["password"];
			global::uartPort = configJson["uart"]["port"];
			global::uartBaudRate = configJson["uart"]["baud_rate"];
			global::fileLengthMs = configJson["file_length_ms"].get<int>();
			configOk = true;
		}
	}
	catch(const std::exception& e)
	{
		std::cerr << "Failed to load config: " << e.what() << std::endl;
	}
	if(!configOk)
	{
		// create a valid config
		configJson["ntrip"]["host"] = global::ntripHost;
		configJson["ntrip"]["port"] = global::ntripPort;
		configJson["ntrip"]["mount_point"] = global::ntripMountPoint;
		configJson["ntrip"]["user_name"] = global::ntripUser;
		configJson["ntrip"]["password"] = global::ntripPassword;
		configJson["uart"]["port"] = global::uartPort;
		configJson["uart"]["baud_rate"] = global::uartBaudRate;
		configJson["file_length_ms"] = global::fileLengthMs;
		std::ofstream configFile(configPath);
		configFile << configJson.dump(4);
		std::cout << "Created default config at " << configPath << std::endl;
	}
	std::cout << "Starting GNSS client" << std::endl;
	if(!global::ntripHost.empty() && !global::ntripMountPoint.empty())
	{

		global::gnssClient.setNtripClient(
			global::ntripUser, global::ntripPassword, global::ntripMountPoint, global::ntripHost, std::to_string(global::ntripPort));
	}
	global::gnssClient.setDataCallback(NMEACallback);

	const auto baudrate = baudrate_to_constant(global::uartBaudRate);
	if(baudrate == std::nullopt)
	{
		std::cerr << "Invalid baudrate: " << global::uartBaudRate << std::endl;
		status.reportFailure("Invalid baudrate: " + std::to_string(global::uartBaudRate));
		std::this_thread::sleep_for(std::chrono::seconds(2)); // let the report reach the controller
		return -1;
	}

	bool isOk = global::gnssClient.startListener(global::uartPort, *baudrate);
	if(!isOk)
	{
		status.reportFailure("Failed to open " + global::uartPort);
		std::this_thread::sleep_for(std::chrono::seconds(2)); // let the report reach the controller
		return -1;
	}
	status.reportOk("UART " + global::uartPort + " @ " + std::to_string(global::uartBaudRate) + ", waiting for NMEA");
	std::thread tstatus(statusThread);
	tstatus.detach();
	std::thread tzmq(clientThread);

	Address addr(Ipv4::any(), Port(portNo));
	Http::Endpoint server(addr);

	// Enable ReuseAddr to allow fast restarts
	auto opts = Http::Endpoint::options()
					.threads(1)
					.maxRequestSize(1 * 1024 * 1024) // 1 MB
					.flags(Tcp::Options::ReuseAddr);
	server.init(opts);

	server.setHandler(Http::make_handler<HelloHandler>());
	server.serve();

	tzmq.join();
	return 0;
}