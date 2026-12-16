void f(const char* path) {
    auto* file = std::fopen(path, "rb");
    const char* description = "raw observation";
    (void)file; (void)description;
}
