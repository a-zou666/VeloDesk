use std::{env, fs, path::PathBuf, process::Command};
fn main() {
    let root = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap());
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let version = fs::read_to_string(root.join("VERSION")).unwrap();
    let numeric_version = version.trim().split('-').next().unwrap()
        .split('.').map(|part| part.parse::<u16>().unwrap().to_string())
        .collect::<Vec<_>>().join(",") + ",0";
    assert_eq!(version.trim(), env::var("CARGO_PKG_VERSION").unwrap());
    println!("cargo:rustc-env=RDPPLUS_VERSION={}", version.trim());
    println!("cargo:rerun-if-changed=VERSION");
    println!("cargo:rerun-if-changed=VeloDesk.ico");
    let icon = root
        .join("VeloDesk.ico")
        .canonicalize()
        .unwrap()
        .display()
        .to_string()
        .replace('\\', "/")
        .replace("//?/", "");
    let canonical = root.join("../..").canonicalize().unwrap();
    let repository = PathBuf::from(canonical.to_string_lossy().trim_start_matches("\\\\?\\"));
    let target_arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_else(|_| "x86_64".to_string());
    let is_arm64 = target_arch == "aarch64";
    let cl_rel = if is_arm64 {
        "deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/arm64/cl.exe"
    } else {
        "deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe"
    };
    let webrtc_root = if is_arm64 {
        repository.join("deps/webrtc-arm64")
    } else {
        repository.join("deps/webrtc")
    };
    let webrtc_lib_dir = if webrtc_root.join("release/webrtc.lib").exists() {
        webrtc_root.join("release")
    } else {
        webrtc_root.join("lib")
    };
    let msvc_lib_dir = if is_arm64 {
        repository.join("deps/msvc/VC/Tools/MSVC/14.44.35207/lib/arm64")
    } else {
        repository.join("deps/msvc/VC/Tools/MSVC/14.44.35207/lib/x64")
    };
    cc::Build::new()
        .compiler(repository.join(cl_rel))
        .cpp(true)
        .static_crt(true)
        .warnings(false)
        .flag("/std:c++20")
        .flag("/EHsc")
        .flag("/bigobj")
        .flag("/utf-8")
        .flag("/Zc:__cplusplus")
        .define("WEBRTC_WIN", None)
        .define("NOMINMAX", None)
        .define("WIN32_LEAN_AND_MEAN", None)
        .define("_CRT_SECURE_NO_WARNINGS", None)
        .include(repository.join("core/include"))
        .include(webrtc_root.join("include"))
        .include(webrtc_root.join("include/third_party/abseil-cpp"))
        .include(webrtc_root.join("include/third_party/libyuv/include"))
        .file(root.join("viewer-core/viewer.cpp"))
        .compile("rdpplus_viewer");
    println!(
        "cargo:rustc-link-search=native={}",
        webrtc_lib_dir.display()
    );
    println!("cargo:rustc-link-lib=static=webrtc");
    println!(
        "cargo:rustc-link-search=native={}",
        msvc_lib_dir.display()
    );
    for library in [
        "winhttp",
        "bcrypt",
        "crypt32",
        "secur32",
        "ws2_32",
        "iphlpapi",
        "winmm",
        "dmoguids",
        "wmcodecdspuuid",
        "msdmo",
        "strmiids",
        "ole32",
        "oleaut32",
        "uuid",
        "d3d11",
        "dxgi",
        "dxguid",
        "gdi32",
        "user32",
        "advapi32",
        "shcore",
        "dwmapi",
        "avrt",
        "mfplat",
        "mfuuid",
        "mf",
        "setupapi",
        "propsys",
        "version",
        "imm32",
    ] {
        println!("cargo:rustc-link-lib={library}");
    }
    for file in [
        "viewer-core/viewer.cpp",
        "viewer-core/json.hpp",
        "viewer-core/mf_decoder.hpp",
        "viewer-core/frame_progress.hpp",
        "../../core/include/rdpplus/rdpt/sliding_fec.hpp",
        "viewer-core/rdpt_viewer.hpp",
        "viewer-core/rdpt_fallback_policy.hpp",
        "../../core/include/rdpplus/rdpt/udp_link.hpp",
        "../../core/include/rdpplus/rdpt/relay.hpp",
        "../../core/include/rdpplus/rdpt/control.hpp",
        "../../core/include/rdpplus/rdpt/envelope.hpp",
        "../../core/include/rdpplus/rdpt/receiver.hpp",
        "../../core/include/rdpplus/rdpt/rate.hpp",
        "../../core/include/rdpplus/rdpt/wire.hpp",
        "../../core/include/rdpplus/protocol.hpp",
        "viewer-core/include/rdpplus_viewer.h",
    ] {
        println!("cargo:rerun-if-changed={file}");
    }
    let manifest = out.join("rdpplus.manifest");
    fs::write(
        &manifest,
        r#"<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity version="1.0.0.0" name="VeloDesk.Viewer" type="win32"/>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
    </application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2, PerMonitor</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"#,
    )
    .unwrap();
    let manifest_path = manifest.display().to_string().replace('\\', "/").replace("//?/", "");
    let rc = out.join("rdpplus.rc");
    let res = out.join("rdpplus.res");
    fs::write(&rc,format!("1 ICON \"{icon}\"\n1 24 \"{manifest_path}\"\n1 VERSIONINFO\n FILEVERSION {numeric_version}\n PRODUCTVERSION {numeric_version}\n FILETYPE 1\n BEGIN\n BLOCK \"StringFileInfo\"\n BEGIN\n BLOCK \"040904b0\"\n BEGIN\n VALUE \"FileDescription\", \"VeloDesk\"\n VALUE \"FileVersion\", \"{}\"\n VALUE \"ProductName\", \"VeloDesk\"\n VALUE \"ProductVersion\", \"{}\"\n END\n END\n BLOCK \"VarFileInfo\"\n BEGIN\n VALUE \"Translation\", 0x409, 1200\n END\n END\n",version.trim(),version.trim())).unwrap();
    assert!(
        Command::new("rc.exe")
            .arg("/nologo")
            .arg("/fo")
            .arg(&res)
            .arg(&rc)
            .status()
            .unwrap()
            .success()
    );
    println!("cargo:rustc-link-arg-bins={}", res.display());
}
