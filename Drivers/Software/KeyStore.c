// Entrypoints required by the HarmonyOS client of OpenHarmony's software HUKS engine.
#include "BootKey.h"
#include "hks_core_get_main_key.h"
#include "hks_ability.h"
#include "hks_keyblob.h"
#include "dcm_attest.h"

int32_t HksCoreGetMainKey(const struct HksBlob *message, struct HksBlob *key) {
    (void)message;
    if (!key || key->size < 32 || !key->data)
        return HKS_ERROR_INVALID_ARGUMENT;
    if (ReadBootKey(0x5350, key->data))
        return HKS_ERROR_NO_PERMISSION;
    key->size = 32;
    return HKS_SUCCESS;
}
void RegisterAbilityGetMainKey(void) {
    RegisterAbility(HKS_CRYPTO_ABILITY_GET_MAIN_KEY, (void *)HksCoreGetMainKey);
}
int32_t BoardTokenKey(struct HksAuthTokenKey *key) {
    _Static_assert(sizeof(*key) == 64, "HUKS authentication token ABI");
    return key && !ReadBootKey(0x5351, key) ? HKS_SUCCESS : HKS_ERROR_NO_PERMISSION;
}

// A virtual device cannot provide a vendor-issued attestation chain.
int32_t CreateAttestCertChain(bool anonymous, const struct HksParamSet *key, const struct HksParamSet *params,
                              struct HksBlob *certs, struct HksBlob *raw) {
    return HKS_ERROR_NOT_SUPPORTED;
}
int32_t CreateOfflineAttestCertChain(const struct HksParamSet *key, const struct HksParamSet *params,
                                     struct HksBlob *certs, struct HksBlob *raw) {
    return HKS_ERROR_NOT_SUPPORTED;
}
#define OPTIONAL(name)                                                                                       \
    int32_t name(void) { return HKS_ERROR_NOT_SUPPORTED; }
OPTIONAL(DistributeKeyHdiCheckKeyValidity)
OPTIONAL(DistributeKeyHdiClearRecoveredKey)
OPTIONAL(DistributeKeyHdiExistsRecoveredKey)
OPTIONAL(DistributeKeyHdiLoadKey)
OPTIONAL(DistributeKeyHdiPackKey)
OPTIONAL(DistributeKeyHdiPostPackKey)
OPTIONAL(DistributeKeyHdiPrePackKey)
OPTIONAL(DistributeKeyHdiRecoveryKey)
OPTIONAL(DistributeKeyHdiRefreshKey)
OPTIONAL(DistributeKeyHdiSliceKey)
OPTIONAL(HuksHdiBatchUnwrapKey)
OPTIONAL(HuksHdiDeleteKey)
OPTIONAL(HuksHdiMigrateKey)
OPTIONAL(HuksHdiUnwrapData)
OPTIONAL(HuksHdiUpgradeData)
OPTIONAL(HuksHdiWrapData)
