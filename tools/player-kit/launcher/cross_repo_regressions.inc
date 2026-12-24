// Cross-repository regressions; each CHECK is a behavior, not a bug-count unit.
void test_cross_repo_regressions() {
    using namespace qilin::launcher::ios;
    CHECK(!parse_iso8601("2026-02-30T10:20:30Z"));
    CHECK(!parse_iso8601("2025-02-29T10:20:30Z"));
    CHECK(parse_iso8601("2024-02-29T10:20:30Z").has_value());
    CHECK(!parse_iso8601("2026-12-05T10:20:30.Z"));
    CHECK(!parse_iso8601("2026-12-05T10:20:30+24:00"));
    CHECK(!parse_iso8601("2026-12-05T10:20:30+01:60"));
    Device device;
    device.os_version = "9999999999999999999999999999.1";
    CHECK(device.os_major() == 0 && !device.developer_mode_on());
    CHECK(!parse_plist("<plist><dict/></plist>garbage"));
    CHECK(!parse_plist("<plist/>"));
    CHECK(!parse_plist("<plist><dict/><dict/></plist>"));
    CHECK(!parse_plist("<plist><dict/></plist><!--"));
    CHECK(!parse_plist("<plist><dict><key>x</key><true/><key>x</key><false/></dict></plist>"));
    CHECK(!parse_plist("<plist><real>1e9999</real></plist>"));
    CHECK(!parse_plist("<plist><real>nan</real></plist>"));
    CHECK(!parse_plist("<plist><integer>1.5</integer></plist>"));
    CHECK(parse_plist("<plist><integer>0x10</integer></plist>").has_value());
    for (const char* entity : {"&#0;", "&#xD800;", "&#xFFFF;"})
        CHECK(!parse_plist(std::string("<plist><string>") + entity + "</string></plist>"));
    CHECK(!parse_plist(std::string("<plist><string>a") + char(1) + "</string></plist>"));
    const std::string previous_locale = std::setlocale(LC_NUMERIC, nullptr);
    for (const char* locale : {"de_DE.UTF-8", "German_Germany.1252"}) {
        if (!std::setlocale(LC_NUMERIC, locale)) continue;
        const auto number = parse_plist("<plist><real>1.25</real></plist>");
        CHECK(number && number->number == 1.25);
    }
    std::setlocale(LC_NUMERIC, previous_locale.c_str());
    CHECK(parse_remote_files(R"({"result":[{"name":"x","size":1.5}]})").empty());
    CHECK(parse_remote_files(R"({"result":[{"name":"x","size":1e100}]})").empty());
    CHECK(parse_remote_files(R"({"result":[{"name":"../x","size":1}]})").empty());
    CHECK(parse_remote_files(R"({"result":[{"name":"x/../y","size":1}]})").empty());
    CHECK(!parse_install("installed=999999999999999999999999999999\n"));
    CHECK(!parse_install("installed=1\nexpires=999999999999999999999999999999\n"));
    CHECK(!disc_files("disc.gdi", "18446744073709551617\n1 0 4 2048 track.bin 0\n"));
    CHECK(!disc_files("disc.gdi", "1\n1 0 4 2048 track.bin\n"));
    CHECK(!disc_files("disc.gdi", "1\n1 0 4 2048 track.bin junk\n"));
    CHECK(!disc_files("disc.gdi", "1\n1 0 4 2048 track.bin 0 extra\n"));
    CHECK(!disc_files("disc.cue", "FILE \"track.bin\"\n"));
    CHECK(!disc_files("disc.cue", "FILE \"track.bin\" NONSENSE\n"));
    CHECK(!disc_files("disc.cue", one_track("FILE \"track:stream.bin\" BINARY\n")));
    CHECK(!disc_files("disc.cue", one_track(std::string("FILE \"track") + char(0) + ".bin\" BINARY\n")));
    CHECK(!disc_files("disc.cue", one_track(std::string("FILE \"track") + char(1) + ".bin\" BINARY\n")));
    CHECK(valid_bundle_id(make_bundle_id(std::string(1000, 'a'), 1)));

    CHECK(base64_decode("TQ==") == std::vector<uint8_t>({'M'}));
    CHECK(base64_decode("T W E=\r\n") == std::vector<uint8_t>({'M','a'}));
    CHECK(base64_decode("TW$E=").empty());
    CHECK(base64_decode("TQ==AAAA").empty());
    CHECK(base64_decode("TWE").empty());
    CHECK(base64_decode("TR==").empty());
    CHECK(base64_decode("TWF=").empty());
    const auto tlv = [](uint8_t tag, const std::vector<uint8_t>& content) {
        std::vector<uint8_t> bytes{tag, uint8_t(content.size())};
        bytes.insert(bytes.end(), content.begin(), content.end());
        return bytes;
    };
    const auto append = [](auto& to, const auto& from) { to.insert(to.end(), from.begin(), from.end()); };
    const auto certificate = [&](uint8_t value_tag, std::vector<uint8_t> content, bool extra_value, bool broken_name) {
        auto attribute = tlv(0x06, {0x55,0x04,0x0B});
        append(attribute, tlv(value_tag, content));
        if (extra_value) append(attribute, tlv(0x0C, {'B'}));
        auto name = tlv(0x31, tlv(0x30, attribute));
        if (broken_name) name.push_back(0xFF);
        auto tbs = tlv(0x02, {1});
        for (int i=0;i<3;++i) append(tbs, tlv(0x30, {}));
        append(tbs, tlv(0x30, name));
        return tlv(0x30, tlv(0x30, tbs));
    };
    const std::vector<uint8_t> nonminimal{0x30,0x81,1,0};
    qilin::launcher::ios::detail::Der input{nonminimal.data(), nonminimal.size()}, contents{};
    uint8_t tag = 0;
    CHECK(!qilin::launcher::ios::detail::der_next(input, tag, contents));
    auto valid = certificate(0x0C, {'A'}, false, false);
    CHECK(certificate_subject(valid).has_value());
    valid.push_back(0);
    CHECK(!certificate_subject(valid));
    CHECK(!certificate_subject(certificate(0x0C, {'A'}, false, true)));
    CHECK(!certificate_subject(certificate(0x0C, {'A'}, true, false)));
    CHECK(!certificate_subject(certificate(0x02, {'A'}, false, false)));
    const auto bmp = certificate_subject(certificate(0x1E, {0,0x41,3,0xA9}, false, false));
    CHECK(bmp && bmp->unit == "A\xCE\xA9");
    CHECK(!positive_megabytes("17592186044416"));
    CHECK(positive_megabytes("800") == std::optional<uint64_t>(800));
    CHECK(split_flags("-O2\r\n-DTEST\n-I$kit", "kit") == std::vector<std::string>({"-O2","-DTEST","-Ikit"}));
    CHECK(!portable_plain_name("CON"));
    CHECK(!portable_plain_name("aux.txt"));
    CHECK(!portable_plain_name("com1.exe"));
    CHECK(!portable_plain_name("game?"));
    CHECK(!portable_plain_name("game."));
    CHECK(!portable_plain_name("game "));
    CHECK(portable_plain_name("My Game.exe"));
    CHECK(!portable_plain_name("NUL .txt"));
    CHECK(!portable_plain_name("COM\xC2\xB9.txt"));
    CHECK(!portable_plain_name("lpt\xC2\xB3.txt"));
    CHECK(portable_plain_name("COM\xC2\xB9" "notes.txt"));
    CHECK(!parse_version("v1.2.3", true));
    CHECK(!parse_version("1.2.3\n", true));
    Sha256 snapshot;
    snapshot.add("abc");
    CHECK(snapshot.hex() == sha256_hex("abc"));
    CHECK(snapshot.hex() == sha256_hex("abc"));
    snapshot.add("def");
    CHECK(snapshot.hex() == sha256_hex("abcdef"));


    // Signing failures must refer to a requested capability.
    CHECK(!entitlements_about_memory({"com.apple.developer.kernel.unrelated"}));
    CHECK(entitlements_about_memory({"com.apple.developer.kernel.increased-debugging-memory-limit"}));
    CHECK(!entitlement_refused("error: Profile doesn't include the unrelated entitlement.",
                              {"com.apple.developer.kernel.increased-memory-limit"}));
    CHECK(!entitlement_refused("error: Personal teams do not support this capability.", {}));
    for (const char* name : {".", "./", "dir/", "disc.cue"})
        CHECK(!disc_files("disc.cue", one_track(std::string("FILE \"") + name + "\" BINARY\n")));
    CHECK(!disc_files("", ""));
    CHECK(!disc_files("/discs/", ""));
    for (const char* track : {"x 0 4 2352 t.bin 0", "1 junk 4 2352 t.bin 0", "1 0 9 2352 t.bin 0",
                              "1 0 4 1 t.bin 0", "2 0 4 2352 t.bin 0"})
        CHECK(!disc_files("disc.gdi", std::string("1\n") + track + "\n"));
    CHECK(!disc_files("disc.gdi", "2\n1 0 4 2352 a.bin 0\n1 150 4 2352 b.bin 0\n"));
    for (const std::string& bad : {std::string(1, '\x80'), std::string("\xC0\xAF", 2), std::string("\xED\xA0\x80", 3)})
        CHECK(!parse_plist("<plist><string>" + bad + "</string></plist>"));
    CHECK(parse_plist("<plist><string>\xCE\xA9</string></plist>").has_value());
    CHECK(parse_plist("\xEF\xBB\xBF<plist><dict/></plist>").has_value());
    for (const char* bad : {"1e2", "1.0", "+", "--1"})
        CHECK(!parse_plist(std::string("<plist><integer>") + bad + "</integer></plist>"));
    CHECK(parse_plist("<plist><integer>-42</integer></plist>").has_value());
    CHECK(parse_identities("1) 0123456789ABCDEF0123456789ABCDEF01234567 \"Apple Development: Test\" (CSSMERR_TP_CERT_EXPIRED)\n").empty());

    // Rollout checks for previously completed fixes; excluded from the new count.
    CHECK(!qilin::launcher::json::parse("1e9999"));
    CHECK(!qilin::launcher::json::parse(R"({"x":1,"x":2})"));
    CHECK(!qilin::launcher::json::parse(std::string("\"") + '\x80' + "\""));
    CHECK(!parse_version("1.02.3"));
    CHECK(!parse_version("1.2.3-1-gnothex"));
    CHECK(!split_command(std::string("x\0y", 3)));
    CHECK(split_extensions("iso;ISO\r\nxiso") == std::vector<std::string>({"iso","xiso"}));
}
