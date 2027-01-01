// HarmonyOS hides RefBase RTTI. The public HDI interfaces inherit its ABI.
// Derived from Droidmony chip/build_auth.sh.
extern void *_ZTVN10__cxxabiv117__class_type_infoE[];
__attribute__((visibility("hidden")))
const void *_ZTIN4OHOS7RefBaseE[2] = {_ZTVN10__cxxabiv117__class_type_infoE + 2, "N4OHOS7RefBaseE"};
