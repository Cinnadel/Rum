//! Builds the C++ code in `cpp`.

fn main() {
    println!("cargo:rerun-if-changed=cpp");
    let mut build = cc::Build::new();
    build
        .cpp(true)
        .std("c++20")
        .files([
            "cpp/texture.cpp",
            "cpp/xma.cpp",
            "cpp/abc.cpp",
            "cpp/gfx.cpp",
        ])
        // Copies are hot in debug builds too (see the workspace's dev profile).
        .opt_level(2)
        .warnings(true);
    if build.get_compiler().is_like_msvc() {
        // Exact, unfused arithmetic: XMA's output must not depend on the build.
        build.flag("/fp:precise").flag("/EHsc");
    } else {
        build
            .flag("-ffp-contract=off")
            .flag("-fno-exceptions")
            .flag("-fno-rtti");
    }
    build.compile("larp_formats_cpp");
}
