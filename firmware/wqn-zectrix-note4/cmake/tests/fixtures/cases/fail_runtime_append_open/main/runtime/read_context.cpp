void f() {
    auto* file = std::fopen(choose_path("one", "two"),
        "ab+");
    (void)file;
}
