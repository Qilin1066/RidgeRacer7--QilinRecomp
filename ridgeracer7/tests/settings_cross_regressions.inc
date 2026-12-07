// Public settings entry points must reject embedded string terminators.
void test_cross_game_settings() {
    rr7::Settings settings;
    std::string error;
    for (bool quoted : {false, true}) {
        std::string text = "[display]\ngpu = ";
        if (quoted) text += '"';
        text += "adapter"; text += char(0); text += "suffix";
        if (quoted) text += '"';
        text += '\n';
        if (rr7::parse_settings(text, settings, error)) { ++failures; std::fprintf(stderr, "accepted NUL in GPU setting\n"); }
    }
    if (rr7::parse_settings("[display]\nfullscreen = true\nfullscreen = false\n", settings, error)) {
        ++failures; std::fprintf(stderr, "accepted duplicate scalar settings\n");
    }
}
