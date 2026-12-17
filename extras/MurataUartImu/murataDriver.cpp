#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <Eigen/Geometry>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <libserial/SerialPort.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>
#include <zmq.hpp>

#include "ExtrasUtils.h"

namespace fs = std::filesystem;

// ── Packet definition (must match firmware imu_pkt_t) ────────────────────────
#pragma pack(push, 1)
struct ImuPacket
{
	uint8_t sync;
	uint64_t timestamp_us;
	int32_t rate[3];
	int32_t acc[3];
	int32_t temp;
	uint8_t gps_status; // GPS_* flags below
	uint8_t crc;
};
#pragma pack(pop)
static_assert(sizeof(ImuPacket) == 39, "ImuPacket must match the firmware's 39-byte imu_pkt_t");

// gps_status bits
static constexpr uint8_t GPS_TIME_VALID = 0x01; // locked to PPS at least once: timestamps are Unix time
static constexpr uint8_t GPS_PPS_OK = 0x02; // last PPS < 1.1 s ago (otherwise holding over)
static constexpr uint8_t GPS_NMEA_OK = 0x04; // time label (NMEA/$PTIME) < 1.1 s ago
static constexpr uint8_t GPS_RATE_CAL = 0x08; // CPU clock measured against PPS

static constexpr size_t PKT_SIZE = sizeof(ImuPacket);
static constexpr uint8_t SYNC_BYTE = 0xAA;
// Must match the firmware config.h (SENSITIVITY_RATE2/ACC2, DECIMATION_RATE).
// The decimated Rate_XYZ2 output comes out DECIMATION_RATE times smaller than the
// nominal 1600 LSB/dps (verified against lidar ICP: factor 16.0); Acc_XYZ2 does not.
static constexpr double DECIMATION_RATE = 16.0;
static constexpr double SENSITIVITY_RATE = 1600.0 / DECIMATION_RATE; // LSB / dps
static constexpr double SENSITIVITY_ACC = 3200.0; // LSB / m/s2
static constexpr double GRAVITY = 9.81; // HDMapping expects acceleration in g

// IMU -> lidar rotation (v_lidar = R * v_imu): 180 deg about (1, 1, 0),
// then +90 deg yaw, then an extra 180 deg yaw (net -90 deg yaw).
static const Eigen::Matrix3d IMU_TO_LIDAR =
	Eigen::AngleAxisd(M_PI, Eigen::Vector3d::UnitZ()).toRotationMatrix() *
	Eigen::AngleAxisd(M_PI_2, Eigen::Vector3d::UnitZ()).toRotationMatrix() *
	Eigen::Quaterniond(0.0, M_SQRT1_2, M_SQRT1_2, 0.0).toRotationMatrix();


static uint8_t crc8(const uint8_t* data, size_t len)
{
	uint8_t crc = 0;
	for(size_t i = 0; i < len; i++)
	{
		crc ^= data[i];
		for(int j = 0; j < 8; j++)
			crc = (crc & 0x80) ? (crc << 1) ^ 0x07 : crc << 1;
	}
	return crc;
}

inline double deg2rad(double deg)
{
	return deg * M_PI / 180.0;
}

// ── Config / globals ─────────────────────────────────────────────────────────
namespace
{
std::string getEnvString(const std::string& env, const std::string& def)
{
	const char* p = std::getenv(env.c_str());
	return p ? std::string{p} : def;
}
} // namespace

namespace global
{
std::string directoryName = "MURATA_IMU";
int fileLengthMs = 20000;
std::string uartPort = "/dev/ttyAMA2";
int uartBaud = 921600;
// How long after start to send the $PTIME second label after each PPS (see sendPtime()):
// it seeds the firmware clock from this machine's (RTC/NTP) time. The firmware (imu-core gps_time.c)
// accepts a PPS edge only with a label < 1 s old, so once this stops it ignores PPS and freewheels
// on the calibrated oscillator (gps_status 0x01: time valid, holding over).
// 0 = never, negative = for as long as the driver runs.
int sendPtimeSeconds = 180;
// STM32 watchdog: with no valid packet for resetAfterSeconds, pulse the STM32's NRST (resetGpioChip /
// resetGpioLine, via libgpiod's gpioset/gpioget; the user needs the gpio group). Seen after power-up:
// the link stays garbled until the STM32 is reset. The wait doubles after each reset that doesn't
// help (up to RESET_BACKOFF_MAX_S) and returns to resetAfterSeconds once packets flow. 0 = off.
int resetAfterSeconds = 5;
std::string resetGpioChip = "gpiochip4";
int resetGpioLine = 21;
mandeye::extras::StatusReporter* status = nullptr; // health reports to the controller, owned by main()
} // namespace global

// ── Mode state ───────────────────────────────────────────────────────────────
namespace MODES
{
const static char* SCANNING = "SCANNING";
const static char* STOPPING = "STOPPING";
const static char* UNKNOWN = "UNKNOWN";

const auto SCANNING_ID = std::hash<std::string>{}(SCANNING);
const auto STOPPING_ID = std::hash<std::string>{}(STOPPING);
const auto UNKNOWN_ID = std::hash<std::string>{}(UNKNOWN);
} // namespace MODES

namespace state
{
std::mutex stateMutex;
std::string modeName = MODES::UNKNOWN;
auto hashCode = MODES::UNKNOWN_ID;
std::string continuousScanTarget;
uint64_t timestamp;
std::chrono::steady_clock::time_point lastMessage{}; // last message from the controller
} // namespace state

// The controller publishes every ~125 ms; this long without a message means it stopped or crashed
// (no STOPPING was sent), so the current scan is over.
constexpr auto CONTROLLER_SILENCE_TIMEOUT = std::chrono::seconds(2);

// ── Config ───────────────────────────────────────────────────────────────────
nlohmann::json getConfig(const std::string& configPath)
{
	if(!fs::exists(configPath))
	{
		std::cerr << "Config file does not exist" << std::endl;
		return {};
	}
	std::ifstream f(configPath);
	if(!f.is_open())
	{
		std::cerr << "Failed to open config at " << configPath << std::endl;
		return {};
	}
	try
	{
		nlohmann::json j;
		f >> j;
		return j;
	}
	catch(const nlohmann::json::parse_error& e)
	{
		std::cerr << "Config parse error: " << e.what() << std::endl;
		return {};
	}
}

// ── ZMQ subscriber thread ────────────────────────────────────────────────────
void clientThread()
{
	try
	{
		zmq::context_t ctx(1);
		zmq::socket_t sock(ctx, zmq::socket_type::sub);
		sock.connect("tcp://localhost:5556");
		sock.set(zmq::sockopt::subscribe, "");
		sock.set(zmq::sockopt::conflate, 1);
		std::cout << "Connected to tcp://localhost:5556" << std::endl;

		while(true)
		{
			zmq::message_t msg;
			if(!sock.recv(msg, zmq::recv_flags::none))
				continue;

			auto j = nlohmann::json::parse(std::string(static_cast<char*>(msg.data()), msg.size()));
			if(!j.is_object())
				continue;

			std::lock_guard<std::mutex> lk(state::stateMutex);
			const auto now = std::chrono::steady_clock::now();
			if(now - state::lastMessage > CONTROLLER_SILENCE_TIMEOUT)
			{
				// A (re)started controller sends mode and directory only in its once-a-second long report:
				// forget the previous controller's ones, or its stale SCANNING would collect into the old scan.
				state::modeName = MODES::UNKNOWN;
				state::hashCode = MODES::UNKNOWN_ID;
				state::continuousScanTarget.clear();
			}
			state::lastMessage = now;
			if(j.contains("time"))
				state::timestamp = j["time"].get<uint64_t>();
			if(j.contains("mode"))
			{
				state::modeName = j["mode"].get<std::string>();
				state::hashCode = std::hash<std::string>{}(state::modeName);
			}
			if(j.contains("continousScanDirectory"))
				state::continuousScanTarget = j["continousScanDirectory"].get<std::string>();
		}
	}
	catch(const zmq::error_t& e)
	{
		std::cerr << "ZMQ error: " << e.what() << std::endl;
		std::abort();
	}
}

// ── Row stored in memory ──────────────────────────────────────────────────────
struct ImuRow
{
	uint64_t ts_ns;
	double gx, gy, gz;
	double ax, ay, az;
};

// ── Flush buffer to file in a detached thread ─────────────────────────────────
void saveToFile(std::deque<ImuRow> rows, std::string path)
{
	std::ofstream f(path);
	if(!f)
	{
		std::cerr << "Failed to open " << path << std::endl;
		return;
	}
	f << std::setprecision(9);
	f << "timestamp gyroX gyroY gyroZ accX accY accZ timestampUnix\n";
	for(const auto& r : rows)
		f << r.ts_ns << ' ' << r.gx << ' ' << r.gy << ' ' << r.gz << ' ' << r.ax << ' ' << r.ay << ' ' << r.az << ' ' << r.ts_ns << '\n';
	std::cout << "Saved " << rows.size() << " rows to " << path << std::endl;
}

static LibSerial::BaudRate toBaudRate(int baud)
{
	switch(baud)
	{
	case 115200: return LibSerial::BaudRate::BAUD_115200;
	case 230400: return LibSerial::BaudRate::BAUD_230400;
	case 460800: return LibSerial::BaudRate::BAUD_460800;
	case 921600: return LibSerial::BaudRate::BAUD_921600;
	default:
		std::cerr << "Unsupported baud " << baud << ", using 921600" << std::endl;
		return LibSerial::BaudRate::BAUD_921600;
	}
}

// The PPS edge (FakePPS, from this machine's clock) tells the firmware when a
// second starts; this tells it which second: $PTIME,<unix seconds>*HH, with HH
// the XOR of the characters between '$' and '*'. Sent once per second, well
// after the edge, naming the second whose edge just happened.
static void sendPtime(LibSerial::SerialPort& serial, int64_t& lastSent)
{
	const auto now = std::chrono::system_clock::now().time_since_epoch();
	const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
	const int64_t sec = ms / 1000;
	const int64_t frac = ms % 1000;
	if(sec == lastSent || frac < 200 || frac >= 900)
		return;
	lastSent = sec;
	const std::string body = "PTIME," + std::to_string(sec);
	uint8_t ck = 0;
	for(char c : body)
		ck ^= static_cast<uint8_t>(c);
	char tail[8];
	snprintf(tail, sizeof tail, "*%02X\r\n", ck);
	serial.Write("$" + body + tail);
}

static constexpr int RESET_BACKOFF_MAX_S = 300;

// Pulses the STM32's NRST low for 20 ms, then reads the line back, which leaves it an input so the
// board's pull-up releases the reset (an output left high would fight a debugger's reset).
static bool resetStm32()
{
	const std::string line = std::to_string(global::resetGpioLine);
	const std::string cmd = "gpioset -m time -u 20000 " + global::resetGpioChip + " " + line + "=0 && gpioget " +
							global::resetGpioChip + " " + line + " > /dev/null";
	return std::system(cmd.c_str()) == 0;
}

// ── IMU UART thread ──────────────────────────────────────────────────────────
int murataThread()
{
	LibSerial::SerialPort serial;
	try
	{
		serial.Open(global::uartPort);
		serial.SetBaudRate(toBaudRate(global::uartBaud));
		serial.SetCharacterSize(LibSerial::CharacterSize::CHAR_SIZE_8);
		serial.SetParity(LibSerial::Parity::PARITY_NONE);
		serial.SetStopBits(LibSerial::StopBits::STOP_BITS_1);
		serial.SetFlowControl(LibSerial::FlowControl::FLOW_CONTROL_NONE);
	}
	catch(const LibSerial::OpenFailed&)
	{
		std::cerr << "Failed to open " << global::uartPort << std::endl;
		if(global::status)
			global::status->reportFailure("Failed to open " + global::uartPort);
		return -1;
	}
	std::cout << "Opened " << global::uartPort << " @ " << global::uartBaud;
	if(global::sendPtimeSeconds < 0)
		std::cout << ", sending $PTIME";
	else if(global::sendPtimeSeconds > 0)
		std::cout << ", sending $PTIME for the first " << global::sendPtimeSeconds << " s";
	std::cout << std::endl;
	int64_t lastPtime = -1;
	auto ptimeStart = std::chrono::steady_clock::now();
	bool sendingPtime = global::sendPtimeSeconds != 0;
	auto lastValidPacket = std::chrono::steady_clock::now(); // or the last reset: when the watchdog's wait started
	int resetWaitSeconds = global::resetAfterSeconds;
	int resetCount = 0;

	std::deque<ImuRow> buffer;
	auto fileStartTime = std::chrono::steady_clock::now();
	auto statsTime = std::chrono::steady_clock::now();
	int pktCount = 0, errCount = 0;
	bool collecting = false;
	std::string collectTarget; // scan directory of the data in `buffer`, kept from while that scan was running
	uint64_t droppedRows = 0; // rows that could not be saved (no scan directory / directory not creatable)

	uint8_t buf[PKT_SIZE];

	for(;;)
	{
		if(sendingPtime)
		{
			if(global::sendPtimeSeconds > 0 && std::chrono::steady_clock::now() - ptimeStart >= std::chrono::seconds(global::sendPtimeSeconds))
			{
				sendingPtime = false;
				std::cout << "Stopped sending $PTIME after " << global::sendPtimeSeconds << " s" << std::endl;
			}
			else
				sendPtime(serial, lastPtime);
		}

		// ── STM32 watchdog ────────────────────────────────────────────────────
		if(global::resetAfterSeconds > 0 && std::chrono::steady_clock::now() - lastValidPacket >= std::chrono::seconds(resetWaitSeconds))
		{
			resetCount++;
			const std::string msg = "No valid IMU packet for " + std::to_string(resetWaitSeconds) + " s (" + std::to_string(errCount) +
									" bad bytes): resetting the STM32 (reset " + std::to_string(resetCount) + ")";
			std::cerr << msg << std::endl;
			if(global::status)
				global::status->reportFailure(msg);
			if(!resetStm32())
				std::cerr << "STM32 reset failed: gpioset " << global::resetGpioChip << " " << global::resetGpioLine << std::endl;
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			serial.FlushIOBuffers();
			// The STM32 starts without time: send $PTIME again for a full window.
			ptimeStart = std::chrono::steady_clock::now();
			sendingPtime = global::sendPtimeSeconds != 0;
			lastPtime = -1;
			lastValidPacket = std::chrono::steady_clock::now();
			resetWaitSeconds = std::min(resetWaitSeconds * 2, RESET_BACKOFF_MAX_S);
			errCount = 0;
			statsTime = lastValidPacket;
		}

		// ── Sync on 0xAA ──────────────────────────────────────────────────────
		// 200 ms timeouts, not 0 (= wait forever): the watchdog above must also run when the line is silent.
		try
		{
			uint8_t b;
			serial.ReadByte(b, 200);
			if(b != SYNC_BYTE)
			{
				errCount++;
				continue;
			}
			buf[0] = b;
			for(size_t i = 1; i < PKT_SIZE; i++)
				serial.ReadByte(buf[i], 200);
		}
		catch(const LibSerial::ReadTimeout&)
		{
			continue;
		}

		if(crc8(buf, PKT_SIZE - 1) != buf[PKT_SIZE - 1])
		{
			errCount++;
			continue;
		}

		ImuPacket pkt;
		memcpy(&pkt, buf, PKT_SIZE);
		pktCount++;
		lastValidPacket = std::chrono::steady_clock::now();
		if(resetWaitSeconds != global::resetAfterSeconds)
		{
			std::cout << "IMU packets flowing again after " << resetCount << " STM32 reset(s)" << std::endl;
			resetWaitSeconds = global::resetAfterSeconds;
		}

		// ── Decode into row ───────────────────────────────────────────────────
		ImuRow row;
		row.ts_ns = pkt.timestamp_us * 1000ULL;
		const Eigen::Vector3d gyr = IMU_TO_LIDAR * Eigen::Vector3d(pkt.rate[0], pkt.rate[1], pkt.rate[2]) * deg2rad(1.0 / SENSITIVITY_RATE);
		const Eigen::Vector3d acc = IMU_TO_LIDAR * Eigen::Vector3d(pkt.acc[0], pkt.acc[1], pkt.acc[2]) / (SENSITIVITY_ACC * GRAVITY);
		row.gx = gyr.x();
		row.gy = gyr.y();
		row.gz = gyr.z();
		row.ax = acc.x();
		row.ay = acc.y();
		row.az = acc.z();

		// ── Read mode ─────────────────────────────────────────────────────────
		size_t state_id;
		std::string scanTarget;
		bool controllerAlive;
		{
			std::lock_guard<std::mutex> lk(state::stateMutex);
			state_id = state::hashCode;
			scanTarget = state::continuousScanTarget;
			controllerAlive = state::lastMessage != std::chrono::steady_clock::time_point{} &&
							  std::chrono::steady_clock::now() - state::lastMessage < CONTROLLER_SILENCE_TIMEOUT;
		}
		const bool scanning = state_id == MODES::SCANNING_ID && controllerAlive;

		// ── Accumulate to memory ──────────────────────────────────────────────
		if(scanning)
		{
			if(!collecting)
			{
				collecting = true;
				fileStartTime = std::chrono::steady_clock::now();
			}
			if(!scanTarget.empty())
				collectTarget = scanTarget;
			buffer.push_back(row);
		}

		// ── Flush: time rotation or stop ──────────────────────────────────────
		const bool timeUp =
			collecting &&
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - fileStartTime).count() > global::fileLengthMs;
		// Flush on any mode other than SCANNING: with conflate=1 the STOPPING message
		// can be overwritten by the next mode before we see it, losing the last buffer.
		// Also flush when the controller went silent: it stopped or crashed without sending STOPPING.
		const bool stopping = collecting && !scanning;

		if(timeUp || stopping)
		{
			// Into the directory of the scan the rows belong to: after a controller restart the published
			// directory is already the next scan's (or still empty). Never a relative path.
			std::error_code ec;
			const fs::path dir = fs::path(collectTarget) / global::directoryName;
			if(collectTarget.empty())
			{
				std::cerr << "No scan directory known, dropping " << buffer.size() << " IMU rows" << std::endl;
				droppedRows += buffer.size();
			}
			else if(!fs::create_directories(dir, ec) && ec)
			{
				std::cerr << "Cannot create " << dir << ": " << ec.message() << ", dropping " << buffer.size() << " IMU rows" << std::endl;
				droppedRows += buffer.size();
			}
			else
			{
				std::string path = (dir / ("murata_imu_" + std::to_string(pkt.timestamp_us) + ".csv")).string();
				// Move buffer ownership to a detached thread — no disk I/O on this thread
				std::thread(saveToFile, std::move(buffer), std::move(path)).detach();
			}
			buffer = {};

			if(stopping)
			{
				if(!controllerAlive)
					std::cerr << "Controller silent, scan ended: flushed IMU data to " << collectTarget << std::endl;
				collecting = false;
				collectTarget.clear();
			}
			else
				fileStartTime = std::chrono::steady_clock::now();
		}

		// ── Stats ─────────────────────────────────────────────────────────────
		auto now = std::chrono::steady_clock::now();
		if(std::chrono::duration_cast<std::chrono::seconds>(now - statsTime).count() >= 1)
		{
			double tp = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
			double imu_ts = double(pkt.timestamp_us) / 1000000.0;
			char gps[8];
			snprintf(gps, sizeof gps, "0x%02X", pkt.gps_status);
			std::cout << "pkts/s: " << pktCount << "  errors: " << errCount << "  diff: " << (tp - imu_ts) << "  gps: " << gps
					  << ((pkt.gps_status & GPS_TIME_VALID) ? "" : " (not synced: µs since boot)") << "  buffered: " << buffer.size()
					  << std::endl;

			if(global::status)
			{
				const bool timeValid = pkt.gps_status & GPS_TIME_VALID;
				nlohmann::json data;
				data["pkts_per_s"] = pktCount;
				data["errors_per_s"] = errCount;
				data["imu_timestamp_s"] = imu_ts;
				data["system_timestamp_s"] = tp;
				data["diff_s"] = tp - imu_ts;
				data["gps_status"] = pkt.gps_status;
				data["gps_time_valid"] = timeValid;
				data["gps_pps_ok"] = bool(pkt.gps_status & GPS_PPS_OK);
				data["gps_nmea_ok"] = bool(pkt.gps_status & GPS_NMEA_OK);
				data["gps_rate_cal"] = bool(pkt.gps_status & GPS_RATE_CAL);
				data["buffered"] = buffer.size();
				data["dropped_rows"] = droppedRows;

				char msg[160];
				snprintf(msg,
						 sizeof msg,
						 "%d pkts/s, %d errors, diff %.6f s, gps %s%s",
						 pktCount,
						 errCount,
						 tp - imu_ts,
						 gps,
						 timeValid ? "" : " (not synced: timestamps are us since boot)");
				// unsynced IMU timestamps can't be matched to the lidar, so that counts as a failure
				global::status->report(timeValid, msg, data);
			}
			pktCount = errCount = 0;
			statsTime = now;
		}
	}
	return -1;
}

// ── Main ─────────────────────────────────────────────────────────────────────
int main(int argc, char** argv)
{
	std::string configPath = getEnvString("EXTRA_MURATA_CONFIG_PATH", "/media/usb/config_murata_imu.json");
	global::directoryName = getEnvString("EXTRA_MURATA_DIRECTORY_NAME", "MURATA_IMU");
	global::uartPort = getEnvString("EXTRA_MURATA_UART_PORT", "/dev/ttyAMA2");
	global::uartBaud = std::stoi(getEnvString("EXTRA_MURATA_UART_BAUD", "921600"));
	global::sendPtimeSeconds = std::stoi(getEnvString("EXTRA_MURATA_SEND_PTIME_S", std::to_string(global::sendPtimeSeconds)));
	if(getEnvString("EXTRA_MURATA_SEND_PTIME", "1") == "0")
		global::sendPtimeSeconds = 0;
	global::resetAfterSeconds = std::stoi(getEnvString("EXTRA_MURATA_RESET_AFTER_S", std::to_string(global::resetAfterSeconds)));
	global::resetGpioChip = getEnvString("EXTRA_MURATA_RESET_GPIO_CHIP", global::resetGpioChip);
	global::resetGpioLine = std::stoi(getEnvString("EXTRA_MURATA_RESET_GPIO_LINE", std::to_string(global::resetGpioLine)));

	std::cout << "Config: " << configPath << std::endl;
	auto configJson = getConfig(configPath);
	if(configJson.is_object() && !configJson.empty())
	{
		std::cout << configJson.dump(4) << std::endl;
		if(configJson.contains("file_length_ms"))
			global::fileLengthMs = configJson["file_length_ms"].get<int>();
		if(configJson.contains("uart_port"))
			global::uartPort = configJson["uart_port"].get<std::string>();
		if(configJson.contains("uart_baud"))
			global::uartBaud = configJson["uart_baud"].get<int>();
		// legacy "send_ptime": false still turns it off; true keeps the default window
		if(configJson.contains("send_ptime") && configJson["send_ptime"].is_boolean() && !configJson["send_ptime"].get<bool>())
			global::sendPtimeSeconds = 0;
		if(configJson.contains("send_ptime_s"))
			global::sendPtimeSeconds = configJson["send_ptime_s"].get<int>();
		if(configJson.contains("reset_after_s"))
			global::resetAfterSeconds = configJson["reset_after_s"].get<int>();
		if(configJson.contains("reset_gpio_chip"))
			global::resetGpioChip = configJson["reset_gpio_chip"].get<std::string>();
		if(configJson.contains("reset_gpio_line"))
			global::resetGpioLine = configJson["reset_gpio_line"].get<int>();
	}
	else
	{
		configJson["file_length_ms"] = global::fileLengthMs;
		configJson["uart_port"] = global::uartPort;
		configJson["uart_baud"] = global::uartBaud;
		configJson["send_ptime_s"] = global::sendPtimeSeconds;
		std::ofstream f(configPath);
		f << configJson.dump(4);
		std::cout << "Created default config at " << configPath << std::endl;
	}
	std::cout << "UART: " << global::uartPort << " @ " << global::uartBaud << std::endl;
	if(global::resetAfterSeconds > 0)
		std::cout << "STM32 watchdog: reset via " << global::resetGpioChip << " line " << global::resetGpioLine << " after "
				  << global::resetAfterSeconds << " s without valid packets" << std::endl;

	mandeye::extras::StatusReporter status("murata_imu");
	global::status = &status;
	status.reportOk("UART " + global::uartPort + " @ " + std::to_string(global::uartBaud) + ", waiting for packets");

	std::thread tzmq(clientThread);
	std::thread timu(murataThread);
	tzmq.join();
	timu.join();
}
