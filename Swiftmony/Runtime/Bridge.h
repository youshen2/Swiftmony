#ifndef SWIFTMONY_BRIDGE_H
#define SWIFTMONY_BRIDGE_H
#include <CoreGraphics/CGDataProvider.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef bool (^SMProgress)(uint64_t bytes);
typedef void (^SMEntry)(const char *name, uint32_t mode, uint64_t size);
typedef void (^SMLog)(const char *text);

typedef struct SMDevice SMDevice;
typedef struct {
    uint64_t instructions, transactions, frames, rxBytes, txBytes;
    uint32_t processes, threads, packagesOpened, verifiedFiles, usedKiB;
    uint8_t ipv4[4];
    bool linkUp, addressAssigned;
    bool jit, restoring, saving;
    bool parameters, manager, graphics, metal, display;
    bool appSpawn, framework, bundles, bundleManager, account, windowManager, lockScreen, launcher,
        hasContent;
} SMState;
typedef void (^SMFrame)(CGDataProviderRef pixels, uint32_t width, uint32_t height);

SMDevice *sm_device_create(void);
void sm_device_destroy(SMDevice *device);
void sm_device_network(SMDevice *device, bool enabled);
void sm_device_audio(SMDevice *device, bool enabled);
void sm_device_battery(SMDevice *device, uint8_t percent, bool charging, bool plugged);
SMState sm_device_read(SMDevice *device, uint64_t previousFrame, SMFrame frame);
void sm_device_touch(SMDevice *device, float x, float y, bool down);
enum { SMMaxTouches = 10 };
void sm_device_contact(SMDevice *device, uint8_t slot, float x, float y, bool down);
void sm_device_key(SMDevice *device, uint16_t code, bool down);
void sm_device_keyboard(SMDevice *device, bool connected);
// Queue software keyboard text, or pass NULL to cancel pending characters.
void sm_device_type(SMDevice *device, const char *text);
void sm_device_mouse(SMDevice *device, bool connected);
void sm_device_motion(SMDevice *device, int32_t dx, int32_t dy);
// Linux high-resolution wheel units. One detent equals 120.
void sm_device_scroll(SMDevice *device, int32_t horizontal, int32_t vertical);
uint16_t sm_keyboard_code(uint16_t hidUsage);
uint16_t sm_keyboard_character(uint8_t character, bool *shift);
char *sm_boot(SMDevice *device, const char *directory, const char *model, const char *serial,
              const uint8_t *storageKey, SMProgress keepGoing, SMLog output);

// All paths except 'directory' are guest paths. Returned errors belong to the caller.
char *sm_list(const char *directory, const char *path, SMEntry visit);
char *sm_execute(const char *directory, const char *model, const char *serial, const char *path,
                 const char *arguments, SMProgress keepGoing, SMLog output);

#ifdef __cplusplus
}
#endif
#endif
