#include "token_key.h"
#include "BootKey.h"

ResultCode GetTokenKey(HksAuthTokenKey *key) {
    _Static_assert(sizeof(*key) == 64, "user_auth token key layout");
    return key && !ReadBootKey(0x5351, key) ? RESULT_SUCCESS : RESULT_BAD_COPY;
}
