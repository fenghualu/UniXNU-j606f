// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// j606f panel backlight service. Port of the gta4l Gta4lBacklight service:
// publishes the OS-facing brightness interface and forwards requests to the
// DSI DCS 0x51 backend in J606fBacklight.c.
//
// The class cannot be named AppleARMBacklight: AppleARMPlatform already owns
// that class. The service copies its own vtable and answers the getMetaClass
// slot with the AppleARMBacklight metaclass, so CoreBrightness and the sandbox
// treat it as the built-in display's backlight.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

extern "C" int j606f_bl_set(uint32_t dbv);
extern "C" volatile uint32_t j606f_backlight_state[8];
extern "C" volatile uint32_t j606f_bl_dsi_state[8];

namespace {
constexpr uint32_t kMinLevel = 0x1;
constexpr uint32_t kMaxLevel = 0xfff;
constexpr uint32_t kBootLevel = 0x7ff;
}

class J606fBacklight : public IOService {
	OSDeclareDefaultStructors(J606fBacklight)
public:
	bool startBacklight();
	IOReturn setProperties(OSObject *properties) override;
	void free() override;
private:
	uint32_t target = kBootLevel;
	uint32_t requests = 0;
	uint32_t lastDone = 0;
	static const OSMetaClass *gAppleClass;

	static const OSMetaClass *appleMetaClass(const OSMetaClassBase *)
	{
		return gAppleClass;
	}
	bool impersonate()
	{
		enum { kSlots = 320, kGetMetaClass = 7 };
		const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
		gAppleClass = name ?
		    OSMetaClass::getMetaClassWithName(name) : nullptr;
		OSSafeReleaseNULL(name);
		if (!gAppleClass) {
			return false;
		}
		uintptr_t *copy = static_cast<uintptr_t *>(
		    IOMalloc(kSlots * sizeof(uintptr_t)));
		if (!copy) {
			return false;
		}
		memcpy(copy, *reinterpret_cast<uintptr_t **>(this),
		    kSlots * sizeof(uintptr_t));
		copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&appleMetaClass);
		__asm__ volatile("dmb ish" ::: "memory");
		*reinterpret_cast<uintptr_t **>(this) = copy;
		return true;
	}
	void publishCalibration()
	{
		/* CoreBrightness display init (18.x) requires these properties; the
		 * values are the reference 16.16 fixed point calibration from the
		 * gta4l 21H461/22H390 working service. */
		static const uint32_t marketing[17] = {
			0x00020000, 0x000663be, 0x000e2287, 0x001a85fe, 0x002c64f8,
			0x004375f1, 0x005dbee3, 0x0077835a, 0x008c0000, 0x00a3f7bb,
			0x00bfec4f, 0x00e0a43c, 0x010705e8, 0x01343788, 0x0169947b,
			0x01a8d448, 0x01f40000,
		};
		OSDictionary *calibration = OSDictionary::withCapacity(10);
		if (!calibration) {
			return;
		}
		static const struct {
			const char *key;
			uint32_t value;
		} numbers[] = {
			{ "current-for-max-backlight", 1291059u },
			{ "current-for-mid-backlight", 361759u },
			{ "hardware-max-current-limit", 1638400u },
			{ "lMaxProduct", 32768000u },
			{ "lMidProduct", 9175040u },
			{ "lMinProduct", 131072u },
			{ "lMaxPanel", 32768000u },
			{ "lMidPanel", 9175040u },
			{ "lMinPanel", 131072u },
		};
		for (unsigned i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) {
			OSNumber *number = OSNumber::withNumber(
			    (unsigned long long)numbers[i].value, 32);
			if (number) {
				calibration->setObject(numbers[i].key, number);
				OSSafeReleaseNULL(number);
			}
		}
		setProperty("backlight-calibration-parameters", calibration);
		OSSafeReleaseNULL(calibration);
		OSData *table = OSData::withBytes(marketing, sizeof(marketing));
		if (table) {
			setProperty("backlight-marketing-table", table);
			OSSafeReleaseNULL(table);
		}
	}

	void publish(uint32_t value)
	{
		OSDictionary *brightness = OSDictionary::withCapacity(3);
		OSDictionary *parameters = OSDictionary::withCapacity(1);
		OSNumber *min = OSNumber::withNumber((unsigned long long)kMinLevel, 32);
		OSNumber *max = OSNumber::withNumber((unsigned long long)kMaxLevel, 32);
		OSNumber *current = OSNumber::withNumber((unsigned long long)value, 32);
		if (brightness && parameters && min && max && current) {
			brightness->setObject("min", min);
			brightness->setObject("max", max);
			brightness->setObject("value", current);
			parameters->setObject("brightness", brightness);
			setProperty("IODisplayParameters", parameters);
		}
		OSSafeReleaseNULL(min);
		OSSafeReleaseNULL(max);
		OSSafeReleaseNULL(current);
		OSSafeReleaseNULL(brightness);
		OSSafeReleaseNULL(parameters);
	}
};

OSDefineMetaClassAndStructors(J606fBacklight, IOService)
const OSMetaClass *J606fBacklight::gAppleClass = nullptr;

bool
J606fBacklight::startBacklight()
{
	publish(kBootLevel);
	publishCalibration();
	j606f_backlight_state[0] = 1;
	const bool impersonated = impersonate();
	j606f_backlight_state[0] = impersonated ? 2 : 1;
	OSNumber *stage = OSNumber::withNumber(impersonated ? 2ULL : 1ULL, 32);
	setProperty("j606f-backlight-stage", stage);
	OSSafeReleaseNULL(stage);
	if (impersonated) {
		setProperty("NativeSandboxGrantProcess", "backboardd");
		setProperty("backlight-control", kOSBooleanTrue);
	}
	registerService();
	j606f_backlight_state[0] = 3;
	IOLog("j606f backlight: started stage=%u\n",
	    (unsigned)(impersonated ? 2u : 1u));
	return true;
}

IOReturn
J606fBacklight::setProperties(OSObject *properties)
{
	OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
	if (!dictionary) {
		return kIOReturnBadArgument;
	}
	OSNumber *brightness = OSDynamicCast(OSNumber,
	    dictionary->getObject("brightness"));
	if (!brightness) {
		return kIOReturnSuccess;
	}
	uint32_t raw = brightness->unsigned32BitValue();
	requests++;
	j606f_backlight_state[1] = requests;

	uint32_t value = raw;
	if (raw == 0u) {
		value = 0u;
	} else {
		if (value < kMinLevel) {
			value = kMinLevel;
		}
		if (value > kMaxLevel) {
			value = kMaxLevel;
		}
	}
	target = value;
	j606f_backlight_state[2] = target;
	lastDone = (uint32_t)j606f_bl_set(target);
	j606f_backlight_state[3] = lastDone;
	{
		static unsigned logs;
		if (logs < 4u || lastDone == 0u) {
			logs++;
			IOLog("j606f backlight: req=%u raw=%u value=%u done=%u\n",
			    requests, raw, target, lastDone);
		}
	}
	publish(target);
	return kIOReturnSuccess;
}

void
J606fBacklight::free()
{
	IOService::free();
}

extern "C" void
j606f_backlight_start(void)
{
	J606fBacklight *backlight = OSTypeAlloc(J606fBacklight);
	if (!backlight || !backlight->init() ||
	    !backlight->attach(IOService::getPlatform()) ||
	    !backlight->startBacklight()) {
		if (backlight) {
			backlight->release();
		}
		return;
	}
	backlight->release();
}
