#include "../Kernel/Process.hpp"
#include "../../../Drivers/DisplayABI.hpp"
#include <string_view>

// Clang embeds the freestanding driver images as data. The guest linker loads
// them into AddressSpace, with no host executable mapping.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
namespace {
const u8 allocator[] = {
#embed "../../../Drivers/Images/Allocator.elf"
};
const u8 composer[] = {
#embed "../../../Drivers/Images/Composer.elf"
};
const u8 graphics[] = {
#embed "../../../Drivers/Images/Graphics.elf"
};
const u8 videoCodec[] = {
#embed "../../../Drivers/Images/Video.elf"
};
const u8 audioDriver[] = {
#embed "../../../Drivers/Images/Audio.elf"
};
const u8 keystore[] = {
#embed "../../../Drivers/Images/KeyStore.elf"
};
const u8 pinAuth[] = {
#embed "../../../Drivers/Images/PinAuth.elf"
};
const u8 userAuth[] = {
#embed "../../../Drivers/Images/UserAuth.elf"
};
const u8 userDevice[] = {
#embed "../../../Drivers/Images/UserDevice.elf"
};
const u8 transport[] = {
#embed "../../../Drivers/Images/Transport.elf"
};
template <size_t Size> File library(const std::string &path, const u8 (&data)[Size]) {
    return {path, S_IFREG | 0555, Size, [ptr = data] { return File::Bytes(ptr, ptr + Size); }};
}
constexpr std::string_view activationProfile = "{\"process\":\"activation_lock\",\"systemability\":[]}\n";
constexpr std::string_view setupPages =
    "[{\"key\":\"activation_lock\",\"action\":\"delete\"},"
    "{\"key\":\"activation_lock_fail\",\"action\":\"delete\"},"
    "{\"key\":\"recover_key\",\"action\":\"delete\"},"
    "{\"key\":\"recovery_key_cloud\",\"action\":\"delete\"}]\n";

// The HDF host indices vary by firmware. Preserve the entire device-specific
// service record for devices connected to the virtual board.
std::string hostConfiguration(std::string_view text) {
    auto key = text.find("\"services\"");
    auto list = text.find('[', key);
    if (list == text.npos)
        return std::string(text);
    std::string result = "{\"services\":[";
    bool first = true;
    int depth = 0;
    size_t start = 0;
    bool quote = false;
    for (size_t i = list + 1; i < text.size(); ++i) {
        char ch = text[i];
        if (ch == '\\' && quote) {
            ++i;
            continue;
        }
        if (ch == '"')
            quote = !quote;
        if (quote)
            continue;
        if (ch == ']' && depth == 0)
            break;
        if (ch == '{' && depth++ == 0)
            start = i;
        if (ch != '}' || --depth != 0)
            continue;
        auto item = text.substr(start, i - start + 1);
        auto field = item.find("\"name\"");
        if (field == item.npos)
            continue;
        auto begin = item.find('"', field + 6);
        if (begin == item.npos)
            continue;
        auto name = item.substr(begin + 1, item.find('"', begin + 1) - begin - 1);
        if (name != "composer_host" && name != "allocator_host" && name != "input_user_host" &&
            name != "power_host" && name != "audio_host" && name != "sensor_host" &&
            name != "vibrator_host" && name != "pin_auth_host" && name != "user_auth_host")
            continue;
        if (!first)
            result += ',';
        result.append(item);
        first = false;
    }
    return result + "]}";
}
} // namespace
#pragma clang diagnostic pop

File Process::boardFile(const std::string &path) {
    if (path.ends_with("/libhuks_ca_hdi.z.so"))
        return library(path, keystore);
    if (path.ends_with("/libpin_auth_interface_service_3.0.z.so"))
        return library(path, pinAuth);
    if (path.ends_with("/libuser_auth_interface_service_4.1.z.so"))
        return library(path, userAuth);
    if (path.ends_with("/libteec.so"))
        return library(path, transport);
    if (path.ends_with("/libuser_auth_tee.z.so"))
        return library(path, userDevice);
    if (path == "/vendor/lib64/libdisplay_composer_vdi_impl.z.so")
        return library(path, composer);
    if (path == "/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so")
        return library(path, allocator);
    if (path == "/vendor/lib64/passthrough/indirect/libOMX_Core.z.so")
        return library(path, videoCodec);
    if (path == "/vendor/lib64/libaudio_primary_impl.z.so")
        return library(path, audioDriver);
    if (path.ends_with("/libboard_buffer_helpers.z.so")) {
        // Vendor media libraries also import private metadata types from the
        // buffer VDI. Let the loader resolve those against the matching image,
        // while the public allocator entry points remain on our memory device.
        auto helpers = volume.lookup("/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so");
        helpers.path = path;
        return helpers;
    }
    if (path.ends_with("_impl.so"))
        return library(path, graphics);
    // Skip HarmonyOS anti-theft activation lock and recovery key setup pages, which
    // depend on Huawei's proprietary TEE trusted apps unavailable on the virtual board.
    if (path == "/system/profile/activation_lock.json")
        return {path, S_IFREG | 0444, activationProfile.size(),
                [] { return File::Bytes(activationProfile.begin(), activationProfile.end()); }};
    if (path == "/sys_prod/etc/oobe")
        return {path, S_IFDIR | 0555, 0, {}};
    if (path == "/sys_prod/etc/oobe/oobe_page.json")
        return {path, S_IFREG | 0444, setupPages.size(),
                [] { return File::Bytes(setupPages.begin(), setupPages.end()); }};
    auto bytes = volume.lookup(path).read();
    if (path.ends_with("/display_manager_config.xml")) {
        // The SwiftUI display fits entirely inside the host safe area.
        std::string xml(bytes.begin(), bytes.end());
        auto set = [&](const std::string &tag, const std::string &value) {
            auto start = xml.find("<" + tag + ">");
            if (start == xml.npos)
                return;
            start += tag.size() + 2;
            auto end = xml.find("</" + tag + ">", start);
            if (end != xml.npos)
                xml.replace(start, end - start, value);
        };
        set("dpi", std::to_string(panel::density));
        set("cutoutArea", "0 0 0 0");
        set("defaultDisplayCutoutPath", "");
        set("defaultDeviceRotationOffset", "0");
        return {path, S_IFREG | 0444, xml.size(), [xml] { return File::Bytes(xml.begin(), xml.end()); }};
    }
    auto data = hostConfiguration(std::string_view((const char *)bytes.data(), bytes.size()));
    return {path, S_IFREG | 0444, data.size(), [data] { return File::Bytes(data.begin(), data.end()); }};
}
