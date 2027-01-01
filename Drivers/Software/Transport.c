// TEEC client for the software user-auth service of the virtual board.
// The only session offered here belongs to this UUID and this boot.
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

typedef union {
    struct {
        uint32_t a, b;
    } value;
    struct {
        void *address;
        uint32_t size;
    } buffer;
} Parameter;

typedef struct {
    uint32_t started, types;
    Parameter args[4];
    void *session;
    int cancelled;
} Operation;

enum {
    Missing = 0xffff5002u,
    Unsupported = 0xffff000au,
    BadParameter = 0xffff0006u,
    UserSession = 0x55494153
};
static const uint8_t authService[16] = {0x6f, 0x79, 0xa7, 0xa3, 0x71, 0xd0, 0x5b, 0x47,
                                        0x91, 0x8b, 0x6e, 0x0c, 0x71, 0x31, 0x60, 0x69};
typedef int AuthService(unsigned, const void *, unsigned, void *, unsigned, void *, unsigned);
static AuthService *invoke;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void loadService(void) {
    void *library = dlopen("libuser_auth_tee.z.so", RTLD_NOW | RTLD_LOCAL);
    if (library)
        invoke = (AuthService *)dlsym(library, "user_auth_tee");
}

unsigned TEEC_InitializeContext(const char *name, void *context) {
    if (!context)
        return BadParameter;
    pthread_once(&once, loadService);
    return invoke ? 0 : Missing;
}
void TEEC_FinalizeContext(void *context) {}

unsigned TEEC_OpenSession(void *context, uint32_t *session, const void *id, unsigned method, const void *data,
                          Operation *op, unsigned *origin) {
    if (origin)
        *origin = 1;
    if (!context || !id || !session)
        return BadParameter;
    if (memcmp(id, authService, sizeof authService) || !invoke)
        return Missing;
    *session = UserSession;
    if (origin)
        *origin = 0;
    return 0;
}
void TEEC_CloseSession(uint32_t *session) {
    if (session)
        *session = 0;
}

unsigned TEEC_InvokeCommand(const uint32_t *session, unsigned command, Operation *op, unsigned *origin) {
    if (origin)
        *origin = 1;
    if (!session || *session != UserSession || !op || !invoke)
        return BadParameter;
    Parameter *args = op->args;
    if (origin)
        *origin = 4;
    return invoke(command, args[0].buffer.address, args[0].buffer.size, args[1].buffer.address,
                  args[1].buffer.size, args[2].buffer.address, args[2].buffer.size)
               ? Missing
               : 0;
}

unsigned TEEC_RegisterSharedMemory(void *context, void *memory) { return Unsupported; }
unsigned TEEC_AllocateSharedMemory(void *context, void *memory) { return Unsupported; }
void TEEC_ReleaseSharedMemory(void *memory) {}
void TEEC_RequestCancellation(Operation *op) {}
unsigned TEEC_SendSecfile(const char *path, void *session) { return Unsupported; }
unsigned TEEC_GetTEEVersion(void) { return 0; }
int tee_open(const char *name, int flags, int mode) { return -1; }
void tee_close(int *fd) {}
int TeeSocket;
