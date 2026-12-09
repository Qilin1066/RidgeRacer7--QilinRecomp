#include "import_names.hpp"

#include <array>
#include <bit>
#include <vector>

namespace qilin {

namespace {

// What follows the name in the text an id is the hash of.
constexpr uint8_t kSuffix[16] = {0x67, 0x59, 0x65, 0x99, 0x04, 0x25, 0x04, 0x90, 0x56, 0x64, 0x27, 0x49, 0x94, 0x89, 0x74, 0x1a};

// SHA-1 (FIPS 180-4). Only the ids use it.
std::array<uint32_t, 5> sha1(const std::vector<uint8_t>& message) {
    std::array<uint32_t, 5> h = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    std::vector<uint8_t> data = message;
    data.push_back(0x80);
    while (data.size() % 64 != 56) data.push_back(0);
    const uint64_t bits = uint64_t{message.size()} * 8;
    for (int shift = 56; shift >= 0; shift -= 8) data.push_back(static_cast<uint8_t>(bits >> shift));
    for (size_t block = 0; block < data.size(); block += 64) {
        uint32_t w[80];
        for (size_t i = 0; i < 16; ++i) {
            const uint8_t* p = data.data() + block + 4 * i;
            w[i] = uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
        }
        for (size_t i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (size_t i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5a827999;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ed9eba1;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8f1bbcdc;
            else f = b ^ c ^ d, k = 0xca62c1d6;
            const uint32_t next = std::rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = next;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    return h;
}

constexpr ImportName kNames[] = {
    // cellGcmSys
    {"cellGcmSys", 0x055bd74d, "cellGcmGetTiledPitchSize"},
    {"cellGcmSys", 0x15bae46b, "_cellGcmInitBody"},
    {"cellGcmSys", 0x21ac3697, "cellGcmAddressToOffset"},
    {"cellGcmSys", 0x3a33c1fd, "_cellGcmFunc15"},
    {"cellGcmSys", 0x4ae8d215, "cellGcmSetFlipMode"},
    {"cellGcmSys", 0x983fb9aa, "cellGcmSetWaitFlip"},
    {"cellGcmSys", 0xa53d12ae, "cellGcmSetDisplayBuffer"},
    {"cellGcmSys", 0xa547adde, "cellGcmGetControlRegister"},
    {"cellGcmSys", 0xa91b0402, "cellGcmSetVBlankHandler"},
    {"cellGcmSys", 0xbd6d60d9, "cellGcmSetInvalidateTile"},
    {"cellGcmSys", 0xd0b1d189, "cellGcmSetTile"},
    {"cellGcmSys", 0xd34a420d, "cellGcmSetZcull"},
    {"cellGcmSys", 0xdc09357e, "cellGcmSetFlip"},
    {"cellGcmSys", 0xe315a0b2, "cellGcmGetConfiguration"},
    {"cellGcmSys", 0xf80196c1, "cellGcmGetLabelAddress"},
    // sceNpMatchingInt
    {"sceNpMatchingInt", 0x474b7b13, "sceNpMatchingJoinRoomGUI"},
    {"sceNpMatchingInt", 0x4a18a89e, "sceNpMatchingSetRoomInfoNoLimit"},
    {"sceNpMatchingInt", 0x92d5c77b, "sceNpMatchingGetRoomListWithoutGUI"},
    {"sceNpMatchingInt", 0xb00f408a, "sceNpMatchingGetRoomListGUI"},
    {"sceNpMatchingInt", 0xb020684e, "sceNpMatchingGetRoomInfoNoLimit"},
    // sceNp
    {"sceNp", 0x03c741a7, "sceNpMatchingGetResult"},
    {"sceNp", 0x04ca5e6a, "sceNpScoreRecordGameData"},
    {"sceNp", 0x05d65dff, "sceNpScoreGetRankingByNpId"},
    {"sceNp", 0x155de760, "sceNpSignalingGetConnectionInfo"},
    {"sceNp", 0x1672170e, "sceNpScoreRecordScore"},
    {"sceNp", 0x168a3117, "sceNpBasicAddPlayersHistory"},
    {"sceNp", 0x259113b8, "sceNpScoreDestroyTitleCtx"},
    {"sceNp", 0x26b3bc94, "sceNpMatchingGetResultGUI"},
    {"sceNp", 0x27c69eba, "sceNpBasicAddFriend"},
    {"sceNp", 0x2ad7837d, "sceNpMatchingAcceptInvitationGUI"},
    {"sceNp", 0x2e1c5068, "sceNpMatchingDestroyCtx"},
    {"sceNp", 0x32cf311f, "sceNpScoreInit"},
    {"sceNp", 0x32febb4c, "sceNpMatchingSearchJoinRoomGUI"},
    {"sceNp", 0x3b02418d, "sceNpScoreGetGameData"},
    {"sceNp", 0x3cc8588a, "sceNpMatchingCreateRoomGUI"},
    {"sceNp", 0x3f0808aa, "sceNpBasicSetPresence"},
    {"sceNp", 0x43b989f5, "sceNpBasicSendMessageAttachment"},
    {"sceNp", 0x4885aa18, "sceNpTerm"},
    {"sceNp", 0x60897c38, "sceNpSignalingActivateConnection"},
    {"sceNp", 0x6356082e, "sceNpSignalingCreateCtx"},
    {"sceNp", 0x64a704cc, "sceNpBasicRecvMessageAttachmentLoad"},
    {"sceNp", 0x6f5e8143, "sceNpScoreCreateTransactionCtx"},
    {"sceNp", 0x8b7bbd73, "sceNpMatchingSendInvitationGUI"},
    {"sceNp", 0x9851f805, "sceNpScoreTerm"},
    {"sceNp", 0xa284bd1d, "sceNpMatchingSetRoomSearchFlag"},
    {"sceNp", 0xa7bff757, "sceNpManagerGetStatus"},
    {"sceNp", 0xa8cf8451, "sceNpSignalingDestroyCtx"},
    {"sceNp", 0xac66568c, "sceNpMatchingCreateCtx"},
    {"sceNp", 0xacb9ee8e, "sceNpBasicUnregisterHandler"},
    {"sceNp", 0xad218faf, "sceNpDrmIsAvailable"},
    {"sceNp", 0xb5cb2d56, "sceNpBasicRecvMessageAttachment"},
    {"sceNp", 0xb9f93bbb, "sceNpScoreCreateTitleCtx"},
    {"sceNp", 0xbcc09fe7, "sceNpBasicRegisterHandler"},
    {"sceNp", 0xbd28fdbf, "sceNpInit"},
    {"sceNp", 0xbdc07fd5, "sceNpManagerGetNetworkTime"},
    {"sceNp", 0xc5f4cf82, "sceNpScoreDestroyTransactionCtx"},
    {"sceNp", 0xca0a2d04, "sceNpSignalingGetConnectionStatus"},
    {"sceNp", 0xd208f91d, "sceNpUtilCmpNpId"},
    {"sceNp", 0xd20d7798, "sceNpMatchingKickRoomMemberWithOpt"},
    {"sceNp", 0xe035f7d6, "sceNpBasicGetEvent"},
    {"sceNp", 0xee5b20d9, "sceNpScoreAbortTransaction"},
    {"sceNp", 0xf42c0df8, "sceNpManagerGetOnlineName"},
    {"sceNp", 0xf806c54c, "sceNpMatchingLeaveRoom"},
    {"sceNp", 0xfbc82301, "sceNpScoreGetRankingByRange"},
    {"sceNp", 0xfd0eb5ae, "sceNpSignalingDeactivateConnection"},
    {"sceNp", 0xfe37a7f4, "sceNpManagerGetNpId"},
    // cellL10n
    {"cellL10n", 0x2ad091c6, "UCS2stoUTF8s"},
    {"cellL10n", 0x317ab7c2, "UTF16toUTF8"},
    // cellFont
    {"cellFont", 0x042e74e3, "cellFontCreateRenderer"},
    {"cellFont", 0x1387c45c, "cellFontGetHorizontalLayout"},
    {"cellFont", 0x21ebb248, "cellFontDestroyRenderer"},
    {"cellFont", 0x297f0e93, "cellFontSetScalePixel"},
    {"cellFont", 0x2da9fd9d, "cellFontGetRenderCharGlyphMetrics"},
    {"cellFont", 0x40d40544, "cellFontEndLibrary"},
    {"cellFont", 0x66a23100, "cellFontBindRenderer"},
    {"cellFont", 0x7ab47f7e, "cellFontEnd"},
    {"cellFont", 0x88be4799, "cellFontRenderCharGlyphImage"},
    {"cellFont", 0x90b9465e, "cellFontRenderSurfaceInit"},
    {"cellFont", 0x98ac5524, "cellFontGetFontIdCode"},
    {"cellFont", 0x9e19072b, "cellFontOpenFontMemory"},
    {"cellFont", 0xa885cc9b, "cellFontOpenFontset"},
    {"cellFont", 0xb276f1f6, "cellFontCloseFont"},
    {"cellFont", 0xb422b005, "cellFontRenderSurfaceSetScissor"},
    {"cellFont", 0xd8eaee9f, "cellFontGetCharGlyphMetrics"},
    {"cellFont", 0xf03dcc29, "cellFontInitializeWithRevision"},
    {"cellFont", 0xf16379fa, "cellFontUnbindRenderer"},
    // cellFontFT
    {"cellFontFT", 0x7a0a83c4, "cellFontInitLibraryFreeTypeWithRevision"},
    // cellUsbd
    {"cellUsbd", 0x0f411262, "cellUsbdInterruptTransfer"},
    {"cellUsbd", 0x254289ac, "cellUsbdOpenPipe"},
    {"cellUsbd", 0x2fb08e1e, "cellUsbdScanStaticDescriptor"},
    {"cellUsbd", 0x5de3af36, "cellUsbdGetPrivateData"},
    {"cellUsbd", 0x63bfdb97, "cellUsbdSetPrivateData"},
    {"cellUsbd", 0x7fe92c54, "cellUsbdRegisterExtraLdd"},
    {"cellUsbd", 0x90460081, "cellUsbdUnregisterExtraLdd"},
    {"cellUsbd", 0x9763e962, "cellUsbdClosePipe"},
    {"cellUsbd", 0x97cf128e, "cellUsbdControlTransfer"},
    {"cellUsbd", 0xd0e766fe, "cellUsbdInit"},
    {"cellUsbd", 0xdb819e03, "cellUsbdGetDeviceLocation"},
    // cellNetCtl
    {"cellNetCtl", 0x04459230, "cellNetCtlNetStartDialogLoadAsync"},
    {"cellNetCtl", 0x0f1f13d3, "cellNetCtlNetStartDialogUnloadAsync"},
    {"cellNetCtl", 0x105ee2cb, "cellNetCtlTerm"},
    {"cellNetCtl", 0xbd5a59fc, "cellNetCtlInit"},
    // sys_net
    {"sys_net", 0x139a9e9b, "sys_net_initialize_network_ex"},
    {"sys_net", 0x1f953b9f, "recvfrom"},
    {"sys_net", 0x6db6e8cd, "socketclose"},
    {"sys_net", 0x9647570b, "sendto"},
    {"sys_net", 0x9c056962, "socket"},
    {"sys_net", 0xb0a59804, "bind"},
    {"sys_net", 0xb68d5625, "sys_net_finalize_network"},
    // sys_io
    {"sys_io", 0x0d5f2c14, "cellPadClearBuf"},
    {"sys_io", 0x0e2dfaad, "cellPadInfoPressMode"},
    {"sys_io", 0x1cf98800, "cellPadInit"},
    {"sys_io", 0x3aaad464, "cellPadGetInfo"},
    {"sys_io", 0x4d9b75d5, "cellPadEnd"},
    {"sys_io", 0x78200559, "cellPadInfoSensorMode"},
    {"sys_io", 0x8b72cda1, "cellPadGetData"},
    {"sys_io", 0xbe5be3ba, "cellPadSetSensorMode"},
    {"sys_io", 0xf83f8182, "cellPadSetPressMode"},
    // sys_fs
    {"sys_fs", 0x2cb51f0d, "cellFsClose"},
    {"sys_fs", 0x3f61245c, "cellFsOpendir"},
    {"sys_fs", 0x4d5ff8e2, "cellFsRead"},
    {"sys_fs", 0x5c74903d, "cellFsReaddir"},
    {"sys_fs", 0x718bf5f8, "cellFsOpen"},
    {"sys_fs", 0x7f4677a8, "cellFsUnlink"},
    {"sys_fs", 0xa397d042, "cellFsLseek"},
    {"sys_fs", 0xecdcf2ab, "cellFsWrite"},
    {"sys_fs", 0xef3efa34, "cellFsFstat"},
    {"sys_fs", 0xff42dcc3, "cellFsClosedir"},
    // cellSpurs
    {"cellSpurs", 0x22aab31d, "cellSpursEventFlagDetachLv2EventQueue"},
    {"cellSpurs", 0x373523d4, "cellSpursEventFlagWait"},
    {"cellSpurs", 0x4e66d483, "cellSpursDetachLv2EventQueue"},
    {"cellSpurs", 0x52cc6c82, "cellSpursCreateTaskset"},
    {"cellSpurs", 0x5ef96465, "_cellSpursEventFlagInitialize"},
    {"cellSpurs", 0x87630976, "cellSpursEventFlagAttachLv2EventQueue"},
    {"cellSpurs", 0x9f72add3, "cellSpursJoinTaskset"},
    {"cellSpurs", 0xa789e631, "cellSpursShutdownTaskset"},
    {"cellSpurs", 0xacfc8dbc, "cellSpursInitialize"},
    {"cellSpurs", 0xb9bc6207, "cellSpursAttachLv2EventQueue"},
    {"cellSpurs", 0xbeb600ac, "cellSpursCreateTask"},
    {"cellSpurs", 0xca4c4600, "cellSpursFinalize"},
    {"cellSpurs", 0xf5507729, "cellSpursEventFlagSet"},
    // cellSysutil
    {"cellSysutil", 0x02ff3c1b, "cellSysutilUnregisterCallback"},
    {"cellSysutil", 0x0bae8772, "cellVideoOutConfigure"},
    {"cellSysutil", 0x189a74da, "cellSysutilCheckCallback"},
    {"cellSysutil", 0x1e930eef, "cellVideoOutGetDeviceInfo"},
    {"cellSysutil", 0x3d1e1931, "cellOskDialogUnloadAsync"},
    {"cellSysutil", 0x3dbd2314, "cellSaveDataListSave"},
    {"cellSysutil", 0x3e22cb4b, "cellMsgDialogOpenErrorCode"},
    {"cellSysutil", 0x40e895d3, "cellSysutilGetSystemParamInt"},
    {"cellSysutil", 0x41bc2ca1, "cellSaveDataFixedSave"},
    {"cellSysutil", 0x4692ab35, "cellAudioOutConfigure"},
    {"cellSysutil", 0x62b0f803, "cellMsgDialogAbort"},
    {"cellSysutil", 0x75bbb672, "cellVideoOutGetNumberOfDevice"},
    {"cellSysutil", 0x7fcfc915, "cellOskDialogLoadAsync"},
    {"cellSysutil", 0x887572d5, "cellVideoOutGetState"},
    {"cellSysutil", 0x938013a0, "cellSysutilGetSystemParamString"},
    {"cellSysutil", 0x9d98afa0, "cellSysutilRegisterCallback"},
    {"cellSysutil", 0xa322db75, "cellVideoOutGetResolutionAvailability"},
    {"cellSysutil", 0xa4ed7dfe, "cellSaveDataDelete"},
    {"cellSysutil", 0xb72bc4e6, "cellDiscGameGetBootDiscInfo"},
    {"cellSysutil", 0xc01b4e7c, "cellAudioOutGetSoundAvailability"},
    {"cellSysutil", 0xc22c79b5, "cellSaveDataAutoLoad"},
    {"cellSysutil", 0xc9645c41, "cellGameDataCheckCreate2"},
    {"cellSysutil", 0xe558748d, "cellVideoOutGetResolution"},
    {"cellSysutil", 0xef5a353d, "cellSaveDataListLoad"},
    {"cellSysutil", 0xf81eca25, "cellMsgDialogOpen"},
    {"cellSysutil", 0xf8a175ec, "cellSaveDataAutoSave"},
    // cellRtc
    {"cellRtc", 0x2cce9cf5, "cellRtcGetCurrentClockLocalTime"},
    {"cellRtc", 0x2f010bfa, "cellRtcTickAddMinutes"},
    {"cellRtc", 0x99b13034, "cellRtcSetTick"},
    {"cellRtc", 0x9dafc0d9, "cellRtcGetCurrentTick"},
    {"cellRtc", 0xc48d5002, "cellRtcConvertUtcToLocalTime"},
    // cellAudio
    {"cellAudio", 0x0b168f92, "cellAudioInit"},
    {"cellAudio", 0x377e0cd9, "cellAudioSetNotifyEventQueue"},
    {"cellAudio", 0x4129fe2d, "cellAudioPortClose"},
    {"cellAudio", 0x5b1e2c73, "cellAudioPortStop"},
    {"cellAudio", 0x74a66af0, "cellAudioGetPortConfig"},
    {"cellAudio", 0x89be28f2, "cellAudioPortStart"},
    {"cellAudio", 0xca5ac370, "cellAudioQuit"},
    {"cellAudio", 0xcd7bc431, "cellAudioPortOpen"},
    {"cellAudio", 0xff3626fd, "cellAudioRemoveNotifyEventQueue"},
    // cellAtrac
    {"cellAtrac", 0x06ddb53e, "cellAtracSetSecondBuffer"},
    {"cellAtrac", 0x0f9667b6, "cellAtracGetChannel"},
    {"cellAtrac", 0x2bfff084, "cellAtracGetStreamDataInfo"},
    {"cellAtrac", 0x46cfc013, "cellAtracAddStreamData"},
    {"cellAtrac", 0x5f62d546, "cellAtracGetMaxSample"},
    {"cellAtrac", 0x66afc68e, "cellAtracSetDataAndGetMemSize"},
    {"cellAtrac", 0x761cb9be, "cellAtracDeleteDecoder"},
    {"cellAtrac", 0x78ba5c41, "cellAtracSetLoopNum"},
    {"cellAtrac", 0x8eb0e65f, "cellAtracDecode"},
    {"cellAtrac", 0x99efe171, "cellAtracIsSecondBufferNeeded"},
    {"cellAtrac", 0xab6b6dbf, "cellAtracGetLoopInfo"},
    {"cellAtrac", 0xb5c11938, "cellAtracGetInternalErrorInfo"},
    {"cellAtrac", 0xbe07f05e, "cellAtracGetSecondBufferInfo"},
    {"cellAtrac", 0xfa293e88, "cellAtracCreateDecoder"},
    // libvdec
    {"libvdec", 0x16698e83, "cellVdecClose"},
    {"libvdec", 0x17c702b9, "cellVdecGetPicItem"},
    {"libvdec", 0x2bf4ddd2, "cellVdecDecodeAu"},
    {"libvdec", 0x807c861a, "cellVdecGetPicture"},
    {"libvdec", 0x824433f0, "cellVdecEndSeq"},  // (the European disc's)
    {"libvdec", 0xb6bbcd5d, "cellVdecOpen"},
    {"libvdec", 0xc757c2aa, "cellVdecStartSeq"},
    {"libvdec", 0xff6f6ebe, "cellVdecQueryAttr"},
    // cellResc: the resolution converter, the European disc's (BCES00009), for its PAL picture
    {"cellResc", 0x01220224, "cellRescGcmSurface2RescSrc"},
    {"cellResc", 0x0d3c22ce, "cellRescSetWaitFlip"},
    {"cellResc", 0x10db5b1a, "cellRescSetDsts"},
    {"cellResc", 0x19a2a967, "cellRescSetPalInterpolateDropFlexRatio"},
    {"cellResc", 0x23134710, "cellRescSetDisplayMode"},
    {"cellResc", 0x25c107e6, "cellRescSetConvertAndFlip"},
    {"cellResc", 0x2ea3061e, "cellRescExit"},
    {"cellResc", 0x516ee89e, "cellRescInit"},
    {"cellResc", 0x5a338cdb, "cellRescGetBufferSize"},
    {"cellResc", 0x6cd0f95f, "cellRescSetSrc"},
    {"cellResc", 0x8107277c, "cellRescSetBufferAddress"},
    {"cellResc", 0xd3758645, "cellRescSetVBlankHandler"},
    // cellAdec
    {"cellAdec", 0x1529e506, "cellAdecDecodeAu"},
    {"cellAdec", 0x487b613e, "cellAdecStartSeq"},
    {"cellAdec", 0x7e4a4a49, "cellAdecQueryAttr"},
    {"cellAdec", 0x847d2380, "cellAdecClose"},
    {"cellAdec", 0x97ff2af1, "cellAdecGetPcm"},
    {"cellAdec", 0xbd75f78b, "cellAdecGetPcmItem"},
    {"cellAdec", 0xd00a6988, "cellAdecOpen"},
    {"cellAdec", 0xe2ea549b, "cellAdecEndSeq"},  // (the European disc's)
    // cellPamf
    {"cellPamf", 0x01067e22, "cellPamfStreamTypeToEsFilterId"},
    {"cellPamf", 0x28b4e2c1, "cellPamfReaderSetStreamWithTypeAndIndex"},
    {"cellPamf", 0x44f5c9e3, "cellPamfGetStreamOffsetAndSize"},
    {"cellPamf", 0x4de501b1, "cellPamfReaderGetPresentationStartTime"},
    {"cellPamf", 0x67fd273b, "cellPamfReaderGetStreamInfo"},
    {"cellPamf", 0x9ab20793, "cellPamfReaderGetStreamTypeAndChannel"},
    {"cellPamf", 0xb8436ee5, "cellPamfReaderInitialize"},
    {"cellPamf", 0xca8181c1, "cellPamfGetHeaderSize"},
    {"cellPamf", 0xd0230671, "cellPamfReaderGetNumberOfSpecificStreams"},
    {"cellPamf", 0xf61609d6, "cellPamfReaderGetPresentationEndTime"},
    // cellDmux
    {"cellDmux", 0x02170d1a, "cellDmuxQueryEsAttr"},
    {"cellDmux", 0x04e7499f, "cellDmuxSetStream"},
    {"cellDmux", 0x05371c8d, "cellDmuxDisableEs"},
    {"cellDmux", 0x21d424f0, "cellDmuxResetEs"},
    {"cellDmux", 0x24ea6474, "cellDmuxReleaseAu"},
    {"cellDmux", 0x42c716b5, "cellDmuxGetAu"},
    {"cellDmux", 0x68492de9, "cellDmuxOpen"},
    {"cellDmux", 0x7b56dc3f, "cellDmuxEnableEs"},
    {"cellDmux", 0x8c692521, "cellDmuxClose"},
    {"cellDmux", 0xa2d4189b, "cellDmuxQueryAttr"},
    // cellSysmodule
    {"cellSysmodule", 0x112a5ee9, "cellSysmoduleUnloadModule"},
    {"cellSysmodule", 0x32267a31, "cellSysmoduleLoadModule"},
    // sysPrxForUser
    {"sysPrxForUser", 0x05c65656, "sys_mempool_try_allocate_block"},
    {"sysPrxForUser", 0x1573dc3f, "sys_lwmutex_lock"},
    {"sysPrxForUser", 0x1bc200f4, "sys_lwmutex_unlock"},
    {"sysPrxForUser", 0x24a1ea07, "sys_ppu_thread_create"},
    {"sysPrxForUser", 0x2f85c0ef, "sys_lwmutex_create"},
    {"sysPrxForUser", 0x350d454e, "sys_ppu_thread_get_id"},
    {"sysPrxForUser", 0x608212fc, "sys_mempool_free_block"},
    {"sysPrxForUser", 0x744680a2, "sys_initialize_tls"},
    {"sysPrxForUser", 0x8461e528, "sys_time_get_system_time"},
    {"sysPrxForUser", 0x9d3c0f81, "sys_mempool_destroy"},
    {"sysPrxForUser", 0xa2c7ba64, "sys_prx_exitspawn_with_level"},
    {"sysPrxForUser", 0xaff080a4, "sys_ppu_thread_exit"},
    {"sysPrxForUser", 0xc3476d0c, "sys_lwmutex_destroy"},
    {"sysPrxForUser", 0xca9a60bf, "sys_mempool_create"},
    {"sysPrxForUser", 0xe0da8efd, "sys_spu_image_close"},
    {"sysPrxForUser", 0xe6f2c1e7, "sys_process_exit"},
    {"sysPrxForUser", 0xebe5f72f, "sys_spu_image_import"},
};

}  // namespace

std::span<const ImportName> import_names() { return kNames; }

uint32_t import_id(std::string_view name) {
    std::vector<uint8_t> text(name.begin(), name.end());
    text.insert(text.end(), std::begin(kSuffix), std::end(kSuffix));
    return std::byteswap(sha1(text)[0]);  // the digest's first four bytes, read little-endian
}

std::string_view import_name(std::string_view library, uint32_t id) {
    for (const ImportName& n : kNames)
        if (n.id == id && n.library == library) return n.name;
    return {};
}

}  // namespace qilin
