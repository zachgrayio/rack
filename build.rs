use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    // Declare custom cfg for VST3 SDK availability
    println!("cargo::rustc-check-cfg=cfg(vst3_sdk)");
    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap();

    // VST3 is only supported on desktop platforms (macOS, Linux, Windows)
    // Skip VST3 SDK setup on iOS/tvOS/watchOS/visionOS
    // Also skip during cargo publish to avoid modifying source directory
    let is_desktop = matches!(target_os.as_str(), "macos" | "linux" | "windows");

    // Detect if we're in a cargo publish verification build
    let current_dir = env::current_dir().unwrap();
    let in_publish_verify = current_dir
        .to_str()
        .map(|s| s.contains("/target/package/"))
        .unwrap_or(false);

    // Determine VST3 SDK path and ensure it's available
    let vst3_sdk_path = if is_desktop && !in_publish_verify {
        ensure_vst3_sdk()
    } else {
        if in_publish_verify {
            eprintln!("Skipping VST3 SDK auto-clone for cargo publish (VST3 support disabled)");
        } else {
            eprintln!("Skipping VST3 SDK setup for {} (VST3 only supported on desktop platforms)", target_os);
        }
        None
    };

    // Check if ASAN should be enabled
    let enable_asan = env::var("CARGO_FEATURE_ASAN").is_ok() || env::var("ENABLE_ASAN").is_ok();

    // Detect docs.rs environment
    let is_docs_rs = env::var("DOCS_RS").is_ok();

    // Compile rack_sys directly with `cc` (no CMake / VS generator / Ninja required)
    let mut build = cc::Build::new();
    build.cpp(true).include("rack-sys/include").warnings(false);

    let is_msvc = env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc");
    if is_msvc {
        build
            .flag("/std:c++20")
            .flag("/EHsc")
            .flag("/Zc:char8_t-")
            .define("NOMINMAX", None)
            .define("NDEBUG", None);
    } else {
        build.flag("-std=c++20");
    }

    let mut has_sources = false;

    // AudioUnit sources (Apple platforms only)
    let is_apple = matches!(target_os.as_str(), "macos" | "ios" | "tvos" | "watchos");
    if is_apple {
        has_sources = true;
        build
            .file("rack-sys/src/rack_au.cpp")
            .file("rack-sys/src/au_scanner.cpp")
            .file("rack-sys/src/au_instance.cpp")
            .flag("-fobjc-arc");
        let is_ios_family = target_os == "ios" || target_os.contains("vision");
        if !is_ios_family {
            build.file("rack-sys/src/au_gui.mm");
        }
    }

    // VST3 sources (desktop platforms when SDK is present)
    let have_vst3 = if let Some(sdk_path) = vst3_sdk_path {
        let sdk_abs = if sdk_path.is_absolute() {
            sdk_path
        } else {
            env::current_dir().unwrap().join(&sdk_path)
        };
        eprintln!("Compiling rack-sys with VST3 SDK at: {}", sdk_abs.display());
        has_sources = true;
        build
            .include(&sdk_abs)
            .file("rack-sys/src/vst3_scanner.cpp")
            .file("rack-sys/src/vst3_instance.cpp")
            .file(sdk_abs.join("public.sdk/source/common/commoniids.cpp"))
            .file(sdk_abs.join("pluginterfaces/base/funknown.cpp"))
            .file(sdk_abs.join("pluginterfaces/base/coreiids.cpp"))
            .file(sdk_abs.join("public.sdk/source/common/commonstringconvert.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/vstinitiids.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/utility/stringconvert.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/module.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/plugprovider.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/hostclasses.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/processdata.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/parameterchanges.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/eventlist.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/connectionproxy.cpp"))
            .file(sdk_abs.join("public.sdk/source/vst/hosting/pluginterfacesupport.cpp"));

        match target_os.as_str() {
            "macos" => {
                build.file(sdk_abs.join("public.sdk/source/vst/hosting/module_mac.mm"));
            }
            "windows" => {
                build.file(sdk_abs.join("public.sdk/source/vst/hosting/module_win32.cpp"));
            }
            _ => {
                build.file(sdk_abs.join("public.sdk/source/vst/hosting/module_linux.cpp"));
            }
        }
        true
    } else {
        eprintln!("VST3 SDK not available - VST3 support will be disabled");
        false
    };

    if have_vst3 {
        println!("cargo:rustc-cfg=vst3_sdk");
    }

    if !has_sources {
        if is_docs_rs {
            build.file("rack-sys/src/stub.cpp");
        } else {
            panic!("No plugin formats available for target_os={target_os}");
        }
    }

    if enable_asan {
        build
            .flag("-fsanitize=address")
            .flag("-fno-optimize-sibling-calls")
            .flag("-fsanitize-address-use-after-scope")
            .flag("-fno-omit-frame-pointer");
        eprintln!("Building with AddressSanitizer enabled");
    }

    // Optimize C++ DSP glue even in debug profiles
    build.opt_level(2);
    build.compile("rack_sys");

    // Platform-specific linking
    match target_os.as_str() {
        "macos" | "ios" | "tvos" | "watchos" => {
            link_apple_frameworks(&target_os);
        }
        "linux" => {
            println!("cargo:rustc-link-lib=dl");
        }
        "windows" => {
            // Link Windows COM, Shell, and Win32 GUI libraries
            println!("cargo:rustc-link-lib=ole32");
            println!("cargo:rustc-link-lib=shell32");
            println!("cargo:rustc-link-lib=user32");
            println!("cargo:rustc-link-lib=gdi32");
        }
        _ => {
            eprintln!("Warning: Unsupported target OS: {}", target_os);
        }
    }

    // Link ASAN runtime if enabled
    if enable_asan {
        println!("cargo:rustc-link-arg=-fsanitize=address");
        println!("cargo:rustc-link-arg=-fno-optimize-sibling-calls");
        println!("cargo:rustc-link-arg=-fsanitize-address-use-after-scope");
        println!("cargo:rustc-link-arg=-fno-omit-frame-pointer");
    }

    // Rerun build script if C++ sources, headers, or build config changes
    println!("cargo:rerun-if-changed=rack-sys/src");
    println!("cargo:rerun-if-changed=rack-sys/include");
    println!("cargo:rerun-if-changed=rack-sys/CMakeLists.txt");
    println!("cargo:rerun-if-changed=rack-sys/external/vst3sdk");

    // Print target for debugging
    eprintln!(
        "Building rack-sys for target: {} ({})",
        env::var("TARGET").unwrap(),
        target_os
    );
}

fn link_apple_frameworks(target_os: &str) {
    // AudioUnit frameworks (macOS and iOS)
    println!("cargo:rustc-link-lib=framework=AudioToolbox");
    println!("cargo:rustc-link-lib=framework=CoreAudio");
    println!("cargo:rustc-link-lib=framework=CoreFoundation");
    println!("cargo:rustc-link-lib=framework=CoreAudioKit");

    // Link platform-specific UI frameworks
    let is_ios_family = target_os == "ios" || target_os.contains("vision");
    if is_ios_family {
        println!("cargo:rustc-link-lib=framework=UIKit");
        eprintln!("Building rack-sys for iOS/visionOS (GUI provided by app extensions)");
    } else {
        println!("cargo:rustc-link-lib=framework=AppKit");
        eprintln!("Building rack-sys for macOS (GUI enabled)");
    }
}

/// Ensure VST3 SDK is available, cloning it if necessary
/// Returns the path to the VST3 SDK, or None if unavailable
fn ensure_vst3_sdk() -> Option<PathBuf> {
    let vst3_sdk_path = PathBuf::from("rack-sys/external/vst3sdk");

    // Check if SDK exists and has content (in source tree)
    // Verify actual source files exist, not just empty directories
    let sdk_exists = vst3_sdk_path.exists()
        && vst3_sdk_path.join("CMakeLists.txt").exists()
        && vst3_sdk_path.join("pluginterfaces/base/funknown.cpp").exists()
        && vst3_sdk_path.join("public.sdk/source/common/commoniids.cpp").exists();

    if sdk_exists {
        eprintln!("VST3 SDK found at {}", vst3_sdk_path.display());
        return Some(vst3_sdk_path);
    }

    eprintln!("VST3 SDK not found in source tree, attempting to clone...");

    // When building from crates.io or a Cargo git checkout, avoid mutating the source dir;
    // clone into OUT_DIR instead (checking both POSIX and Windows path separators).
    let current_dir = env::current_dir().unwrap();
    let dir_str = current_dir.to_string_lossy().replace('\\', "/");
    let in_cargo_cache =
        dir_str.contains("/.cargo/registry/") || dir_str.contains("/.cargo/git/");

    let clone_target = if in_cargo_cache {
        // Building from crates.io or Cargo git cache - clone to OUT_DIR (writable)
        let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
        let sdk_path = out_dir.join("vst3sdk");
        eprintln!(
            "Building from Cargo cache - will clone VST3 SDK to OUT_DIR: {}",
            sdk_path.display()
        );
        sdk_path
    } else {
        // Building from local git checkout - clone to source tree
        vst3_sdk_path.clone()
    };

    // Check if already cloned to target location (with content verification)
    // Verify actual source files exist, not just empty directories
    if clone_target.exists()
        && clone_target.join("CMakeLists.txt").exists()
        && clone_target.join("pluginterfaces/base/funknown.cpp").exists()
        && clone_target.join("public.sdk/source/common/commoniids.cpp").exists() {
        eprintln!("VST3 SDK already exists at {}", clone_target.display());
        return Some(clone_target);
    }

    // Try to initialize git submodule first (for developers who cloned with submodules)
    if !in_cargo_cache {
        let submodule_init = Command::new("git")
            .args(&["submodule", "update", "--init", "--recursive", "rack-sys/external/vst3sdk"])
            .current_dir(&current_dir)
            .output();

        if let Ok(output) = submodule_init {
            // Verify sub-submodules were also initialized (not just empty directories)
            if output.status.success()
                && vst3_sdk_path.join("CMakeLists.txt").exists()
                && vst3_sdk_path.join("pluginterfaces/base/funknown.cpp").exists()
                && vst3_sdk_path.join("public.sdk/source/common/commoniids.cpp").exists() {
                eprintln!("VST3 SDK initialized via git submodule");
                return Some(vst3_sdk_path);
            }
        }
    }

    // Fallback: Clone directly
    eprintln!("Cloning VST3 SDK to {}...", clone_target.display());

    // Create parent directory if it doesn't exist
    if let Some(parent) = clone_target.parent() {
        std::fs::create_dir_all(parent).ok();
    }

    let clone_result = Command::new("git")
        .args(&[
            "clone",
            "--recursive",
            "--depth=1", // Shallow clone to save time
            "https://github.com/steinbergmedia/vst3sdk.git",
            clone_target.to_str().unwrap(),
        ])
        .status();

    match clone_result {
        Ok(status) if status.success() => {
            eprintln!("VST3 SDK cloned successfully to {}", clone_target.display());
            Some(clone_target)
        }
        Ok(status) => {
            eprintln!(
                "Warning: Failed to clone VST3 SDK (exit code: {:?})",
                status.code()
            );
            eprintln!("VST3 support will be disabled.");
            None
        }
        Err(e) => {
            eprintln!("Warning: Failed to execute git clone: {}", e);
            eprintln!("VST3 support will be disabled.");
            eprintln!("Ensure git is installed to enable VST3 support.");
            None
        }
    }
}
