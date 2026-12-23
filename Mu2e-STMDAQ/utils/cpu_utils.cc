#include <thread>

// Include CPU utils header
#include "Mu2e-STMDAQ/utils/async_logger.hh"
#include "Mu2e-STMDAQ/utils/cpu_utils.hh"
#include "Mu2e-STMDAQ/config/include/master_config.hh"

// Define static members for singleton management
std::shared_ptr<cpu_utils> cpu_utils::instance = nullptr;
std::once_flag             cpu_utils::init_flag;

// Allowed cores for NUMA socket 0
const std::vector<int> cpu_utils::socket0_cores = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23};

// Allowed cores for NUMA socket 1
const std::vector<int> cpu_utils::socket1_cores = {24, 25, 26, 27, 28, 29, 30, 31,
                                                   32, 33, 34, 35, 36, 37, 38, 39,
                                                   40, 41, 42, 43, 44, 45, 46, 47};

// Allow cpu to log once logger exists
void cpu_utils::log(const std::string& msg, int level)
{
	std::lock_guard<std::mutex> lock(log_mutex);
	if(logger)
		logger->log(msg, level);
	else if(role == CpuRole::ArtDAQ)
		std::cout << "[STM_BR] " << msg << std::endl;  // boardreader sets no logger; stdout goes to its log
	else
		pending_logs.emplace_back(msg, level);
}

void cpu_utils::set_logger(std::shared_ptr<AsyncLogger> l)
{
	std::lock_guard<std::mutex> lock(log_mutex);
	logger = l;
	for(const auto& [msg, level] : pending_logs)
		logger->log(msg, level);
	pending_logs.clear();
}

// Returns the singleton instance; initializes on first call
std::shared_ptr<cpu_utils> cpu_utils::getInstance(const Config& cfg, CpuRole role)
{
	std::call_once(init_flag, [&]() {
		instance = std::shared_ptr<cpu_utils>(new cpu_utils(cfg, role));
	});

	return instance;
}

// Constructor: sets up configuration, starting core, and detects hardware concurrency
cpu_utils::cpu_utils(const Config& cfg_, CpuRole role_)
    : cfg(cfg_), role(role_), next_core_id(0)
{
	// Query total number of CPU cores
	max_cores = std::thread::hardware_concurrency();

	// Fallback if detection fails
	if(max_cores == 0)
		max_cores = 1;

	// Boardreader takes other numa socket from stmdaq
	const int stmdaq_socket = master_info::get_daq_socket(master_info::channel_from_host(cfg));
	if(role == CpuRole::Standalone)
	{
		socket_id        = stmdaq_socket;
		starting_core_id = cfg.getValue<int>("stm.stmdaq_starting_core");
	}
	else
	{
		socket_id        = 1 - stmdaq_socket;
		starting_core_id = cfg.getValue<int>("stm.artdaq_starting_core");
	}

	allowed_cores = socket_id == 0 ? socket0_cores : socket1_cores;
	//allowed_cores = get_socket_cores(socket_id);

	// Log initialization summary
	std::string role_name = role == CpuRole::Standalone ? "Standalone" : "ArtDAQ";
	log("CPU utils initialised: Role: " + role_name +
	        ", Socket: " + std::to_string(socket_id) +
	        ", Starting core offset: " + std::to_string(starting_core_id) +
	        ",  Managed cores: " + std::to_string(allowed_cores.size()),
	    1);
}

// Main interface: assigns a core to the calling thread and returns the core ID
size_t cpu_utils::get_next_core(const std::string& name)
{
	// A thread name that already has a core keeps it (threads are recreated
	if(role == CpuRole::ArtDAQ)
	{
		std::unique_lock<std::mutex> lock(tracking_mutex);
		auto                         it = named_cores.find(name);
		if(it != named_cores.end())
		{
			const size_t core_id = it->second;
			lock.unlock();
			pin_thread_to_core(core_id, name);
			return core_id;
		}
	}

	// Atomically increment counter and compute core ID using modulo wraparound
	const size_t local_id     = next_core_id.fetch_add(1);
	const size_t logical_core = (starting_core_id + local_id) % allowed_cores.size();
	const size_t core_id      = allowed_cores[logical_core];

	{
		// Lock tracking data structure
		std::lock_guard<std::mutex> lock(tracking_mutex);

		// Warn if this core has already been used
		if(used_cores.find(core_id) != used_cores.end())
		{
			log("CPU utils: Warning! Core " + std::to_string(core_id) +
			        " has already been assigned.",
			    2);
		}
		else
		{
			used_cores.insert(core_id);
		}

		if(role == CpuRole::ArtDAQ)
			named_cores.emplace(name, core_id);

		// Warn if we've assigned more threads than available cores
		if(used_cores.size() > allowed_cores.size())
		{
			log("CPU utils: Warning! Thread count exceeds available cores on socket.", 2);
		}
	}

	// Actually pin the calling thread to the computed core
	pin_thread_to_core(core_id, name);

	return core_id;
}

// Low-level function to pin thread to specific CPU core
void cpu_utils::pin_thread_to_core(size_t core_id, const std::string& name)
{
	// Create and configure a CPU set
	cpu_set_t cpuset;
	// Clear the set
	CPU_ZERO(&cpuset);
	// Add the specified core to the set
	CPU_SET(core_id, &cpuset);

	// Attempt to apply CPU affinity
	const int result = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);

	// Log result to user
	if(result != 0)
	{
		log("CPU utils: Error! Failed to pin " + name + " to core " +
		        std::to_string(core_id) + " (errno " + std::to_string(result) + ")",
		    0);
	}
	else
	{
		log("CPU utils: Pinned " + name + " to core " + std::to_string(core_id), 1);
	}
}
