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
    println!("cargo:rerun-if-changed=../windows-host/RDPPlus.ico");
    let icon = root
        .join("../windows-host/RDPPlus.ico")
        .canonicalize()
        .unwrap()
        .display()
        .to_string()
        .replace('\\', "/")
        .replace("//?/", "");
    let canonical = root.join("../..").canonicalize().unwrap();
    let repository = PathBuf::from(canonical.to_string_lossy().trim_start_matches("\\\\?\\"));
    cc::Build::new()
        .compiler(repository.join("deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe"))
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
        .include(repository.join("deps/webrtc/include"))
        .include(repository.join("deps/webrtc/include/third_party/abseil-cpp"))
        .include(repository.join("deps/webrtc/include/third_party/libyuv/include"))
        .file(root.join("viewer-core/viewer.cpp"))
        .compile("rdpplus_viewer");
    println!(
        "cargo:rustc-link-search=native={}",
        repository.join("deps/webrtc/release").display()
    );
    println!("cargo:rustc-link-lib=static=webrtc");
    println!(
        "cargo:rustc-link-search=native={}",
        repository
            .join("deps/msvc/VC/Tools/MSVC/14.44.35207/lib/x64")
            .display()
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
    ] {
        println!("cargo:rustc-link-lib={library}");
    }
    for file in [
        "viewer-core/viewer.cpp",
        "viewer-core/json.hpp",
        "viewer-core/mf_decoder.hpp",
        "viewer-core/rdpt_viewer.hpp",
        "../../core/include/rdpplus/rdpt/udp_link.hpp",
        "../../core/include/rdpplus/rdpt/relay.hpp",
        "../../core/include/rdpplus/rdpt/control.hpp",
        "../../core/include/rdpplus/rdpt/envelope.hpp",
        "../../core/include/rdpplus/rdpt/receiver.hpp",
        "../../core/include/rdpplus/rdpt/rate.hpp",
        "../../core/include/rdpplus/rdpt/wire.hpp",
        "../../core/include/rdpplus/rdpt/stun.hpp",
        "viewer-core/media_path.hpp",
        "viewer-core/deadline_transformer.hpp",
        "../../core/include/rdpplus/buffer_watch.hpp",
        "../../core/include/rdpplus/frame_deadline.hpp",
        "../../core/include/rdpplus/media_request.hpp",
        "../../core/include/rdpplus/protocol.hpp",
        "viewer-core/include/rdpplus_viewer.h",
    ] {
        println!("cargo:rerun-if-changed={file}");
    }
    let rc = out.join("rdpplus.rc");
    let res = out.join("rdpplus.res");
    fs::write(&rc,format!("1 ICON \"{icon}\"\n1 VERSIONINFO\n FILEVERSION {numeric_version}\n PRODUCTVERSION {numeric_version}\n FILETYPE 1\n BEGIN\n BLOCK \"StringFileInfo\"\n BEGIN\n BLOCK \"040904b0\"\n BEGIN\n VALUE \"FileDescription\", \"RDPPlus\"\n VALUE \"FileVersion\", \"{}\"\n VALUE \"ProductName\", \"RDPPlus\"\n VALUE \"ProductVersion\", \"{}\"\n END\n END\n BLOCK \"VarFileInfo\"\n BEGIN\n VALUE \"Translation\", 0x409, 1200\n END\n END\n",version.trim(),version.trim())).unwrap();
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
