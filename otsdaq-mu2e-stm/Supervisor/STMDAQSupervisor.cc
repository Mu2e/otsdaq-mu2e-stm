#include "otsdaq-mu2e-stm/Supervisor/STMDAQSupervisor.h"
#include "Mu2e-STMDAQ/frontend/stm_frontend.hh"

using namespace ots;

XDAQ_INSTANTIATOR_IMPL(STMDAQSupervisor)

//==============================================================================
// Constructor
STMDAQSupervisor::STMDAQSupervisor(xdaq::ApplicationStub* s) : CoreSupervisorBase(s)
{
	__SUP_COUT__ << "Constructor." << __E__;

	//clean up any leftover DQMS that didn't close properly
	std::string commandResponse = StringMacros::exec("pgrep -f app.py | xargs kill -9");

	__SUP_COUT__ << "Constructed." << __E__;
}

//==============================================================================
// Destructor
STMDAQSupervisor::~STMDAQSupervisor(void)
{
	__SUP_COUT__ << "Destroying..." << __E__;
	__SUP_COUT__ << "Destructed." << __E__;
}

void STMDAQSupervisor::stopDAQ()
{
	__SUP_COUT__ << "Triggering stop..." << __E__;

	// Trigger stop for all threads
	stop::trigger_user_stop();

	stmFE_.reset();

	__SUP_COUT__ << "DAQ stopped cleanly." << __E__;
}

//==============================================================================
/// transitionConfiguring
void STMDAQSupervisor::transitionConfiguring(toolbox::Event::Reference e)
{
	__SUP_COUT__ << "transitionConfiguring" << __E__;

	CoreSupervisorBase::configureInit();

	failureReported_ = false;
	stop::reset_stops();

	if(stmFE_)
	{
		__SUP_COUT__ << "STMDAQ already configured, skipping reconfigure (halt first)"
		             << __E__;
		CoreSupervisorBase::transitionConfiguring(e);
		return;
	}

	if(configured_)
	{
		Config::getInstance().reinit();
	}
	configured_ = true;

	stmFE_ = std::make_shared<STMfrontend>();

	// Get the channel for DQM log file labelling
	int currentChannel = stmFE_->return_channel();
	//HPGe DQM start
	if(currentChannel == 0)
	{
		std::string commandResponse = StringMacros::exec(
		    "nohup python $STM_DQM > $STM_DQM_LOG/dqmout_HPGe.log 2>&1 &");
	}
	//LaBr DQM start
	else
	{
		std::string commandResponse = StringMacros::exec(
		    "nohup python $STM_DQM > $STM_DQM_LOG/dqmout_LaBr.log 2>&1 &");
	}

	CoreSupervisorBase::transitionConfiguring(e);
}

//==============================================================================
/// transitionStarting
void STMDAQSupervisor::transitionStarting(toolbox::Event::Reference e)
{
	__SUP_COUT__ << "transitionStarting" << __E__;

	CoreSupervisorBase::transitionStarting(e);

	if(daqStarted_)
	{
		__SUP_COUT__ << "STMDAQ already started, skipping start (stop first)" << __E__;
		return;
	}

	stop::reset_stops();
	// Start STMDAQ
	stmFE_->run_reset_readout();
	stmFE_->start_stmdaq();
	daqStarted_ = true;
}

//==============================================================================
/// transitionResuming
void STMDAQSupervisor::transitionResuming(toolbox::Event::Reference e)
{
	__SUP_COUT__ << "transitionResuming" << __E__;
	CoreSupervisorBase::transitionResuming(e);
}

//==============================================================================
/// transitionHalting
void STMDAQSupervisor::transitionHalting(toolbox::Event::Reference e)
{
	__SUP_COUT__ << "transitionHalting" << __E__;

	if(stop::should_critical_stop() && stmFE_)
	{
		__SUP_COUT__ << "Critical stop — deferring cleanup to background" << __E__;
		stop::trigger_user_stop();
		auto fe = std::move(stmFE_);
		std::thread([fe]() mutable {
			fe->shutdown_threads(std::chrono::seconds(30));
			fe.reset();
		}).detach();
	}
	else
	{
		stopDAQ();
	}

	std::string commandResponse = StringMacros::exec("pgrep -f app.py | xargs kill -9");

	daqStarted_ = false;

	CoreSupervisorBase::transitionHalting(e);
}

void STMDAQSupervisor::transitionStopping(toolbox::Event::Reference e)
{
	__SUP_COUT__ << "transitionStopping" << std::endl;

	// Stop steps are ordered across subsystems (CFO stops event generation -> DTCs and
	// STM DAQ stop -> artdaq stops): subsystem-iterations under a top-level, plain
	// iterations when standalone. The STM DAQ keeps reading until the CFO has stopped
	// event generation, i.e. until STOP_SUBSYSTEM_ITERATION_OFFSET_STM_DAQ steps after
	// the system ready-for-stop step.
	const unsigned int systemMaxReady =
	    RunControlStateMachine::getMaxReadyForEventGenerationStopIteration();
	const unsigned int stmDaqStopIteration =
	    systemMaxReady + STOP_SUBSYSTEM_ITERATION_OFFSET_STM_DAQ;
	const unsigned int stopIteration =
	    RunControlStateMachine::getSubsystemSyncStepIndex();

	if(stopIteration < stmDaqStopIteration)
	{
		__SUP_COUT_INFO__ << "Delaying STM DAQ stop until stop step "
		                  << stmDaqStopIteration << " (now " << stopIteration
		                  << ", event generation stops at step " << systemMaxReady << ")"
		                  << __E__;
		RunControlStateMachine::indicateSubsystemSyncStepWork();
		return;
	}

	if(stopIteration == stmDaqStopIteration)
	{
		__SUP_COUT_INFO__ << "Stopping STM DAQ at stop step " << stopIteration << __E__;
		std::this_thread::sleep_for(std::chrono::milliseconds(2500));

		stop::trigger_user_stop();

		// Close thread manager but leave FE
		if(stmFE_)
		{
			stmFE_->close_threads();
		}

		stop::reset_stops();

		daqStarted_ = false;
	}
	// else the STM DAQ was already stopped at its step; others are still stopping

	CoreSupervisorBase::transitionStopping(e);
}

std::vector<SupervisorInfo::SubappInfo> STMDAQSupervisor::getSubappInfo(void)
{
	SupervisorInfo::SubappInfo info;

	info.name           = "STMDAQ";
	info.detail         = "";
	info.lastStatusTime = time(0);
	info.progress       = 100;
	info.url            = "";
	info.class_name     = "STMDAQ ";

	if(stop::should_critical_stop())
	{
		info.status = RunControlStateMachine::HALTED_STATE_NAME;
		if(!failureReported_)
		{
			failureReported_ = true;
			__SUP_SS__ << "STMDAQ critical stop detected. Please go to halted -> "
			              "configured to restart."
			           << __E__;
			__SUP_COUT_ERR__ << ss.str();
			theStateMachine_.setErrorMessage(ss.str());
			sendAsyncExceptionToGateway(ss.str(), false, false);
		}
	}

	else
		info.status = theStateMachine_.getCurrentStateName();

	std::vector<SupervisorInfo::SubappInfo> output;
	output.push_back(info);

	return output;
}
