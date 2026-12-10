#include "otsdaq-mu2e-stm/FEInterfaces/ROCStoppingTargetMonitorInterface.h"

#include <unistd.h>  //used for usleep(microseconds)
#include "otsdaq/Macros/InterfacePluginMacros.h"

using namespace ots;

#undef __MF_SUBJECT__
#define __MF_SUBJECT__ "FE-ROCStoppingTargetMonitorInterface"

//=========================================================================================
ROCStoppingTargetMonitorInterface::ROCStoppingTargetMonitorInterface(
    const std::string&       rocUID,
    const ConfigurationTree& theXDAQContextConfigTree,
    const std::string&       theConfigurationPath)
    : ROCCoreVInterface(rocUID, theXDAQContextConfigTree, theConfigurationPath)
{
	INIT_MF("." /*directory used is USER_DATA/LOG/.*/);

	__COUT_INFO__ << "ROCStoppingTargetMonitorInterface instantiated with link: "
	              << linkID_ << " and EventWindowDelayOffset = " << delay_ << __E__;

	/*ConfigurationTree rocTypeLink =
	    Configurable::getSelfNode().getNode("ROCTypeLinkTable");

	STMParameter_1_ = rocTypeLink.getNode("NumberParam1").getValue<int>();

	STMParameter_2_ = rocTypeLink.getNode("TrueFalseParam2").getValue<bool>();

	STMParameter_3_ = rocTypeLink.getNode("tempColumn1").getValueAsString();

	std::string STMParameter_3 = rocTypeLink.getNode("STMMustBeUniqueParam1").getValue<std::string>();

        __FE_COUTV__(STMParameter_1_);
        __FE_COUTV__(STMParameter_2_);
	__FE_COUTV__(STMParameter_3);*/

	// std::string STMParameter_3 =
	// rocTypeLink.getNode("STMMustBeUniqueParam1").getValue<std::string>();

	__FE_COUTV__(STMParameter_1_);
	__FE_COUTV__(STMParameter_2_);
	//    __FE_COUTV__(STMParameter_3);
}

//==========================================================================================
ROCStoppingTargetMonitorInterface::~ROCStoppingTargetMonitorInterface(void)
{
	// NOTE:: be careful not to call __FE_COUT__ decoration because it uses the
	// tree and it may already be destructed partially
	__COUT__ << FEVInterface::interfaceUID_ << " Destructor" << __E__;
}

//============================================================================================
void ROCStoppingTargetMonitorInterface::writeEmulatorRegister(uint16_t address,
                                                              uint16_t data_to_write)
{
	__FE_COUT__ << "Calling write ROC Emulator register: link number " << std::dec
	            << linkID_ << ", address = " << address
	            << ", write data = " << data_to_write << __E__;

	return;
}

//==================================================================================================
uint16_t ROCStoppingTargetMonitorInterface::readEmulatorRegister(uint16_t address)
{
	__FE_COUT__ << "Calling read ROC Emulator register: link number " << std::dec
	            << linkID_ << ", address = " << address << __E__;

	return -1;
}

//==================================================================================================
// DTC link to the STM ROC is only enabled while running to avoid FW issues: start() enables it,
// and configure(), stop() and halt() disable it.
void ROCStoppingTargetMonitorInterface::setDTCLinkEnabled(bool               enable,
                                                          const std::string& transition)
{
	__FE_COUT_INFO__ << transition << ": " << (enable ? "Enabling" : "Disabling")
	                 << " DTC link " << linkID_ << " for STM ROC" << __E__;
	if(enable)
		getDTC()->EnableLink(linkID_);
	else
		getDTC()->DisableLink(linkID_);

	auto linkEnable = getDTC()->ReadLinkEnabled(linkID_);
	__FE_COUT__ << transition << ": DTC link " << linkID_
	            << " TransmitEnable=" << linkEnable.TransmitEnable
	            << " ReceiveEnable=" << linkEnable.ReceiveEnable << __E__;
}  // end setDTCLinkEnabled()

//==================================================================================================
void ROCStoppingTargetMonitorInterface::configure(void)
{
	// The DTC has checked link ready and the ROC firmware version before this;
	// configure() may be called again on later sub-steps, which is harmless.
	setDTCLinkEnabled(false, "Configure");
	return;
}

//==============================================================================
void ROCStoppingTargetMonitorInterface::halt(void)
{
	__COUT_INFO__ << "In ::halt()" << event_number_ << __E__;
	// halt can come from Running/Paused (e.g. after an error), so make sure the
	// link is off. Never throw here: halt must succeed.
	try
	{
		setDTCLinkEnabled(false, "Halt");
	}
	catch(const std::exception& e)
	{
		__FE_COUT_WARN__ << "Halt: failed to disable DTC link " << linkID_
		                 << " for STM ROC: " << e.what() << __E__;
	}
	catch(...)
	{
		__FE_COUT_WARN__ << "Halt: failed to disable DTC link " << linkID_
		                 << " for STM ROC (unknown exception)" << __E__;
	}
	return;
}

//==============================================================================
void ROCStoppingTargetMonitorInterface::pause(void)
{
	__COUT_INFO__ << "In ::pause()" << event_number_ << __E__;
	return;
}

//==============================================================================
void ROCStoppingTargetMonitorInterface::resume(void)
{
	__COUT_INFO__ << "In ::resume()" << event_number_ << __E__;
	return;
}

//==============================================================================
void ROCStoppingTargetMonitorInterface::start(std::string runNumber)
{
	setDTCLinkEnabled(true, "Start");

	// The ROC has to lock back onto the link before the run's DTC SoftReset and
	// the CFO run plan.
	if(!getDTC()->WaitForLinkReady(linkID_, 500 /*us*/, 2.0 /*seconds*/))
	{
		__FE_SS__ << "STM ROC on DTC link " << linkID_
		          << " was not ready 2s after enabling the link at Start." << __E__;
		__FE_SS_THROW__;
	}
	__FE_COUT_INFO__ << "Start: DTC link " << linkID_ << " for STM ROC is ready."
	                 << __E__;
	return;
}

//==============================================================================
void ROCStoppingTargetMonitorInterface::stop(void)
{
	setDTCLinkEnabled(false, "Stop");
	return;
}

//==============================================================================
bool ROCStoppingTargetMonitorInterface::running(void) { return false; }

DEFINE_OTS_INTERFACE(ROCStoppingTargetMonitorInterface)
