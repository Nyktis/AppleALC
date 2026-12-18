//
//  kern_alc257.cpp
//  AppleALC
//

#include "kern_alc257.hpp"
#include <IOKit/IOService.h>

namespace ALC257 {
namespace {
	constexpr uint32_t HeadsetCodec = 0x10EC0257;
	constexpr uint8_t PinInput = 0x20;
	constexpr uint8_t PinOutput = 0xC0;
	constexpr size_t HdaNodeParent = 0x18;
	constexpr const char *HeadsetInputReady = "alc-headset-input-ready";

	using HdaNodeValue = uint32_t (*)(void *);
	using HdaNodeId = uint16_t (*)(void *);
	using HdaNodeVerb = IOReturn (*)(void *, uint16_t, uint16_t, unsigned int *);
	using HdaWidgetAtIndex = void *(*)(void *, uint32_t);
	using HdaWidgetWithId = void *(*)(void *, uint16_t);
	HdaNodeValue hdaNodeVendor {nullptr};
	HdaNodeValue hdaNodeType {nullptr};
	HdaNodeId hdaNodeId {nullptr};
	HdaNodeVerb hdaNodeVerb {nullptr};
	HdaNodeValue hdaPinCapabilities {nullptr};
	HdaNodeValue hdaWidgetCount {nullptr};
	HdaWidgetAtIndex hdaWidgetAtIndex {nullptr};
	HdaWidgetWithId hdaWidgetWithId {nullptr};
	HdaWidgetAtIndex hdaPinWithType {nullptr};

	/**
	 *  Original AppleHDAFunctionGroup and AppleHDAWidget methods.
	 */
	mach_vm_address_t orgFunctionGroupInit {0};
	mach_vm_address_t orgFunctionGroupPower {0};
	mach_vm_address_t orgPinSetControl {0};
	bool callbacksReady {false};

	bool headsetInputGroupReady(void *group) {
		if (!callbacksReady || !group || hdaNodeVendor(group) != HeadsetCodec)
			return false;
		auto parent = *reinterpret_cast<OSObject **>(static_cast<uint8_t *>(group) + HdaNodeParent);
		auto codec = OSDynamicCast(IOService, parent);
		return codec && codec->getProperty(HeadsetInputReady) == kOSBooleanTrue;
	}

	IOReturn isHeadsetInput(void *widget, bool &input) {
		input = false;
		if (!callbacksReady || !widget || hdaNodeVendor(widget) != HeadsetCodec || hdaNodeType(widget) != 4)
			return kIOReturnSuccess;
		auto group = *reinterpret_cast<void **>(static_cast<uint8_t *>(widget) + HdaNodeParent);
		if (!headsetInputGroupReady(group) || hdaWidgetWithId(group, hdaNodeId(widget)) != widget || !hdaPinWithType(group, 2) || !(hdaPinCapabilities(widget) & PinInput))
			return kIOReturnSuccess;

		unsigned int config = 0;
		auto result = hdaNodeVerb(widget, 0xF1C, 0, &config);
		if (result != kIOReturnSuccess)
			return result;
		if (config == UINT32_MAX)
			return kIOReturnIOError;
		// Jack microphones outside the internal location share the headset circuitry.
		input = (config >> 30) == 0 && ((config >> 20) & 0xF) == 0xA && ((config >> 24) & 0x30) != 0x10;
		return kIOReturnSuccess;
	}

	IOReturn pinSetControl(void *widget, uint8_t control) {
		bool input = false;
		if (!(control & PinOutput)) {
			auto result = isHeadsetInput(widget, input);
			if (result != kIOReturnSuccess)
				return result;
			if (input)
				control |= PinInput;
		}

		auto result = FunctionCast(pinSetControl, orgPinSetControl)(widget, control);
		if (result != kIOReturnSuccess || !input)
			return result;

		unsigned int actual = 0;
		result = hdaNodeVerb(widget, 0xF07, 0, &actual);
		if (result != kIOReturnSuccess)
			return result;
		if (actual == UINT32_MAX || (actual & 0xE0) != (control & 0xE0)) {
			SYSLOG("alc", "headset input readback failed for node %u: %X", hdaNodeId(widget), actual);
			return kIOReturnIOError;
		}
		return kIOReturnSuccess;
	}

	IOReturn restoreHeadsetInput(void *group) {
		if (!headsetInputGroupReady(group))
			return kIOReturnSuccess;
		unsigned int power = 0;
		auto result = hdaNodeVerb(group, 0xF05, 0, &power);
		if (result != kIOReturnSuccess)
			return result;
		if (power & 0x1FF)
			return kIOReturnNotReady;

		for (uint32_t i = 0, count = hdaWidgetCount(group); i < count; i++) {
			auto widget = hdaWidgetAtIndex(group, i);
			bool input = false;
			result = isHeadsetInput(widget, input);
			if (result != kIOReturnSuccess)
				return result;
			if (!input)
				continue;
			unsigned int control = 0;
			result = hdaNodeVerb(widget, 0xF07, 0, &control);
			if (result != kIOReturnSuccess)
				return result;
			if (control == UINT32_MAX)
				return kIOReturnIOError;
			if (control & PinOutput)
				continue;
			if (control & PinInput)
				continue;
			result = pinSetControl(widget, PinInput);
			if (result != kIOReturnSuccess)
				return result;
			SYSLOG("alc", "ALC257 input node %u restored to %02X", hdaNodeId(widget), control | PinInput);
		}
		return kIOReturnSuccess;
	}

	IOReturn functionGroupInit(void *group, uint16_t nid, OSObject *owner, OSObject *codec, void *deviceId, bool aggregate) {
		auto service = OSDynamicCast(IOService, owner);
		if (callbacksReady && service)
			service->removeProperty(HeadsetInputReady);
		auto result = FunctionCast(functionGroupInit, orgFunctionGroupInit)(group, nid, owner, codec, deviceId, aggregate);
		if (result != kIOReturnSuccess || !callbacksReady || hdaNodeVendor(group) != HeadsetCodec)
			return result;
		if (!service)
			return kIOReturnUnsupported;
		// Construction-time pin clearing finishes before the input dependency is applied.
		service->setProperty(HeadsetInputReady, kOSBooleanTrue);
		unsigned int power = 0;
		result = hdaNodeVerb(group, 0xF05, 0, &power);
		if (result != kIOReturnSuccess)
			return result;
		// Apple returns the newly constructed AFG to D3 before normal audio activation.
		if ((power & 0x1FF) == 0x33) {
			SYSLOG("alc", "ALC257 headset input configured for D0 activation");
			return kIOReturnSuccess;
		}
		result = restoreHeadsetInput(group);
		SYSLOG("alc", "ALC257 headset input initialization %08X", result);
		return result;
	}

	IOReturn functionGroupPower(void *group, uint32_t state, bool force) {
		auto result = FunctionCast(functionGroupPower, orgFunctionGroupPower)(group, state, force);
		// The original method completes the physical AFG transition inside Apple's power operation.
		if (result == kIOReturnSuccess && state == 0)
			result = restoreHeadsetInput(group);
		return result;
	}
} // namespace

void processKext(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
#if defined(__x86_64__)
	// AppleHDANode stores its parent at +0x18 in this object ABI.
	auto nodeInit = patcher.solveSymbol(index, "__ZN12AppleHDANode13initForNodeIDEtP8OSObjectS1_", address, size);
	const uint8_t parentStore[] {0x48, 0x89, 0x57, 0x18}; // mov [rdi+0x18], rdx
	if (!nodeInit || memcmp(reinterpret_cast<const void *>(nodeInit + 0x30), parentStore, sizeof(parentStore))) {
		SYSLOG("alc", "unsupported AppleHDANode parent ABI for headset input");
		patcher.clearError();
		return;
	}

	hdaNodeVendor = reinterpret_cast<HdaNodeValue>(patcher.solveSymbol(index, "__ZN12AppleHDANode15vendorProductIDEv", address, size));
	hdaNodeType = reinterpret_cast<HdaNodeValue>(patcher.solveSymbol(index, "__ZN12AppleHDANode4typeEv", address, size));
	hdaNodeId = reinterpret_cast<HdaNodeId>(patcher.solveSymbol(index, "__ZN12AppleHDANode6nodeIDEv", address, size));
	hdaNodeVerb = reinterpret_cast<HdaNodeVerb>(patcher.solveSymbol(index, "__ZN12AppleHDANode7runVerbEttPj", address, size));
	hdaPinCapabilities = reinterpret_cast<HdaNodeValue>(patcher.solveSymbol(index, "__ZN14AppleHDAWidget18getPinCapabilitiesEv", address, size));
	hdaWidgetCount = reinterpret_cast<HdaNodeValue>(patcher.solveSymbol(index, "__ZN21AppleHDAFunctionGroup14getWidgetCountEv", address, size));
	hdaWidgetAtIndex = reinterpret_cast<HdaWidgetAtIndex>(patcher.solveSymbol(index, "__ZN21AppleHDAFunctionGroup17getWidgetForIndexEj", address, size));
	hdaWidgetWithId = reinterpret_cast<HdaWidgetWithId>(patcher.solveSymbol(index, "__ZN21AppleHDAFunctionGroup19getWidgetWithNodeIDEt", address, size));
	hdaPinWithType = reinterpret_cast<HdaWidgetAtIndex>(patcher.solveSymbol(index, "__ZN21AppleHDAFunctionGroup19getPinWidgetForTypeEj", address, size));
	if (!hdaNodeVendor || !hdaNodeType || !hdaNodeId || !hdaNodeVerb || !hdaPinCapabilities || !hdaWidgetCount || !hdaWidgetAtIndex || !hdaWidgetWithId || !hdaPinWithType) {
		SYSLOG("alc", "missing AppleHDA methods for headset input");
		patcher.clearError();
		return;
	}

	KernelPatcher::RouteRequest requests[] {
		KernelPatcher::RouteRequest("__ZN21AppleHDAFunctionGroup13initForNodeIDEtP8OSObjectS1_P11DevIdStructb", functionGroupInit, orgFunctionGroupInit),
		KernelPatcher::RouteRequest("__ZN21AppleHDAFunctionGroup13setPowerStateEjb", functionGroupPower, orgFunctionGroupPower),
		KernelPatcher::RouteRequest("__ZN14AppleHDAWidget13pinSetControlEh", pinSetControl, orgPinSetControl)
	};
	callbacksReady = patcher.routeMultiple(index, requests, address, size);
	SYSLOG("alc", "ALC257 headset input retention %s", callbacksReady ? "prepared" : "unavailable");
#endif
}
} // namespace ALC257
