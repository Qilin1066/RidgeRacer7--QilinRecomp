package io.github.qilin1066.ridgeracer7;

// What the launcher says about the device's Vulkan version (tested on a desktop JVM: LauncherRulesTest).
//
// Vulkan 1.3 is mandatory (the owner's decision): a device below it can neither build nor play, and
// is told its version and the one needed. (Android answers with the version the maker declared, 0 for none.)
final class VulkanSupport {
    private static final int NEEDED = 0x00403000;  // 1.3.0, as VK_MAKE_API_VERSION packs it

    private VulkanSupport() {}

    static boolean enough(int version) { return version >= NEEDED; }

    // "Vulkan 1.1", or "no Vulkan" for a device that declares none.
    static String name(int version) {
        return version <= 0 ? "no Vulkan" : "Vulkan " + (version >> 22 & 0x7F) + "." + (version >> 12 & 0x3FF);
    }

    static String status(int version) {
        return "This device has " + name(version) + ". The game needs Vulkan 1.3.";
    }
}
