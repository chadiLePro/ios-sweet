/* Included only on A52 from the existing IOHIDEventService implementation.
 * Discovery/queue ABI only: no controller access and no synthetic events.
 * DT-declared panel size: ss_dsi_panel_S6E3FC3_AMS646YD04_FHD,
 * qcom,mdss-pan-physical-{width,height}-dimension = BE32 67,150.
 * Read from target TWRP, 2026-12-01; not a measured touch calibration.
 */
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include "../a52q_ui_bridge.h"

class A52HIDDigitizer : public IOHIDEventService {
    OSDeclareDefaultStructors(A52HIDDigitizer);
public:
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Digitizer; }
    virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Dig_TouchScreen; }
    virtual IOReturn newUserClient(task_t task, void *securityID, UInt32 type,
        OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
protected:
    virtual OSString *getTransport() APPLE_KEXT_OVERRIDE { return OSString::withCString("Virtual"); }
    virtual OSString *getProduct() APPLE_KEXT_OVERRIDE { return OSString::withCString("A52 development digitizer"); }
    /* Unassigned virtual IDs, not an Apple or touch-controller identity. */
    virtual UInt32 getVendorID() APPLE_KEXT_OVERRIDE { return 0; }
    virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0; }
};
OSDefineMetaClassAndStructors(A52HIDDigitizer, IOHIDEventService);

bool A52HIDDigitizer::start(IOService *provider)
{
    int enabled = 0;
    if (!PE_parse_boot_argn("a52q_ui", &enabled, sizeof(enabled)) || !enabled) return false;
    DTEntry display;
    const void *value;
    unsigned size;
    UInt32 width, height;
    if (SecureDTLookupEntry(NULL, "/arm-io/disp0", &display) != kSuccess ||
        SecureDTGetProperty(display, "compatible", &value, &size) != kSuccess ||
        size != sizeof("a52q,display") || memcmp(value, "a52q,display", size)) return false;
    if (SecureDTGetProperty(display, "canvas-width", &value, &size) != kSuccess || size != sizeof(width)) return false;
    memcpy(&width, value, sizeof(width));
    if (SecureDTGetProperty(display, "canvas-height", &value, &size) != kSuccess || size != sizeof(height)) return false;
    memcpy(&height, value, sizeof(height));
    if (width != 1080 || height != 2400 || !IOHIDEventService::start(provider)) return false;
    setProperty(kIOHIDManufacturerKey, "A52 development");
    setProperty("DisplayIntegrated", kOSBooleanTrue);
    setProperty("SurfaceWidth", (unsigned long long)(67U << 16), 32);
    setProperty("SurfaceHeight", (unsigned long long)(150U << 16), 32);
    setProperty("A52QDiscoveryOnly", kOSBooleanTrue);
    setProperty("A52QInputHardwareAvailable", kOSBooleanFalse);
    registerService();
    IOLog("A52Q HID: discovery digitizer registered; canvas=1080x2400 surface=67x150mm hardware-events=0\n");
    a52q_ui_observe(5, "hid_registered class=A52HIDDigitizer canvas=1080x2400 surface_mm=67x150 hardware_events=0");
    return true;
}

IOReturn A52HIDDigitizer::newUserClient(task_t task, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
    IOReturn result = IOHIDEventService::newUserClient(task, securityID, type, properties, handler);
    char body[128];
    snprintf(body, sizeof(body), "hid_open class=A52HIDDigitizer type=%08x ret=%08x hardware_events=0",
        (unsigned)type, (unsigned)result);
    a52q_ui_observe(5, body);
    return result;
}

/*
 * V70: starts the A52 key and touch polling threads (bsd/dev/a52q_keys.c,
 * a52q_touch.c) once IOKit matches IOResources, after the scheduler runs.
 * Events reach iOS through SweetHIDButtons/SweetHIDTouch above.
 */
extern "C" void a52q_keys_init(void);
extern "C" void a52q_touch_init(void);
extern "C" void a52q_usb_init(void);

class A52QInput : public IOService {
    OSDeclareDefaultStructors(A52QInput);
public:
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(A52QInput, IOService);

bool A52QInput::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    IOLog("A52Q INPUT: starting keys and touch\n");
    a52q_keys_init();
    a52q_touch_init();
    /* V86: USB NCM network; its thread waits for the root mount. */
    a52q_usb_init();
    return true;
}
