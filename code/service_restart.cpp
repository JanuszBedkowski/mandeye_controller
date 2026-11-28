#include "service_restart.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace mandeye
{
void RequestServiceRestart()
{
	static std::atomic<bool> requested{false};
	if(requested.exchange(true))
	{
		return; // already on its way down
	}
	std::cout << "Service restart requested via API, exiting so systemd restarts the service" << std::endl;
	std::thread([]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		std::cout.flush();
		std::cerr.flush();
		// _Exit: skip static destructors, the worker threads are still running
		std::_Exit(EXIT_FAILURE);
	}).detach();
}
} // namespace mandeye
