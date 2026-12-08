use std::ffi::OsStr;
use std::fs;
use std::io::Write;
use std::path::Path;
use std::process::{Command, Stdio};

use tempfile::tempdir;
use zalo_rust::media::{
    drain_next_czmh_frame, parse_media_helper_cameras_json, resolve_media_helper_exe_with,
    CzmhFrameKind, CZMH_FLAG_IDR, CZMH_HEADER_SIZE, CZMH_MAX_PAYLOAD_BYTES,
};

fn helper_bin_name() -> &'static str {
    if cfg!(target_os = "windows") {
        "ctdozlite-media-helper.exe"
    } else {
        "ctdozlite-media-helper"
    }
}

fn create_dummy_executable(path: &Path) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).expect("create parent dir");
    }
    fs::write(path, b"#!/bin/sh\nexit 0\n").expect("write dummy executable");
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mut perms = fs::metadata(path).expect("metadata").permissions();
        perms.set_mode(0o755);
        fs::set_permissions(path, perms).expect("chmod +x");
    }
}

fn build_czmh_packet(kind: u8, flags: u8, width: u16, height: u16, payload: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(CZMH_HEADER_SIZE + payload.len());
    out.extend_from_slice(b"CZMH");
    out.push(kind);
    out.push(flags);
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&width.to_le_bytes());
    out.extend_from_slice(&height.to_le_bytes());
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(payload);
    out
}

#[test]
fn resolve_media_helper_exe_with_respects_priority_and_fallbacks() {
    let tmp = tempdir().expect("tempdir");
    let bin = helper_bin_name();

    let env_exe = tmp.path().join("env_override").join(bin);
    let sibling_exe = tmp.path().join("exe_dir").join(bin);
    let sibling_bin_exe = tmp.path().join("exe_dir_nested").join("bin").join(bin);
    let ws_build_exe = tmp
        .path()
        .join("workspace")
        .join("tools")
        .join("media-helper")
        .join("build")
        .join(bin);
    let ws_root_exe = tmp
        .path()
        .join("workspace_root_only")
        .join("tools")
        .join("media-helper")
        .join(bin);

    create_dummy_executable(&env_exe);
    create_dummy_executable(&sibling_exe);
    create_dummy_executable(&sibling_bin_exe);
    create_dummy_executable(&ws_build_exe);
    create_dummy_executable(&ws_root_exe);

    let quoted_env = format!("\"{}\"", env_exe.display());
    assert_eq!(
        resolve_media_helper_exe_with(
            Some(OsStr::new(&quoted_env)),
            Some(sibling_exe.parent().expect("parent")),
            Some(&tmp.path().join("workspace")),
        ),
        Some(env_exe.clone())
    );

    // Non-existent override falls through to exe_dir sibling.
    let missing_env = tmp.path().join("missing").join(bin);
    assert_eq!(
        resolve_media_helper_exe_with(
            Some(missing_env.as_os_str()),
            Some(sibling_exe.parent().expect("parent")),
            Some(&tmp.path().join("workspace")),
        ),
        Some(sibling_exe)
    );

    // Sibling `bin/` subdirectory is checked before workspace fallback.
    assert_eq!(
        resolve_media_helper_exe_with(
            None,
            Some(&tmp.path().join("exe_dir_nested")),
            Some(&tmp.path().join("workspace")),
        ),
        Some(sibling_bin_exe)
    );

    // Explicit workspace build fallback.
    let isolated_exe_dir = tmp.path().join("isolated_exe");
    fs::create_dir_all(&isolated_exe_dir).expect("create isolated exe dir");
    assert_eq!(
        resolve_media_helper_exe_with(
            None,
            Some(&isolated_exe_dir),
            Some(&tmp.path().join("workspace")),
        ),
        Some(ws_build_exe.clone())
    );

    // Workspace `tools/media-helper/<bin>` fallback when `build/` lacks binary.
    assert_eq!(
        resolve_media_helper_exe_with(
            None,
            Some(&isolated_exe_dir),
            Some(&tmp.path().join("workspace_root_only")),
        ),
        Some(ws_root_exe)
    );

    // Ancestor walk from `target/debug/deps` finds `tools/media-helper/build/<bin>`.
    let cargo_deps_dir = tmp
        .path()
        .join("workspace")
        .join("target")
        .join("debug")
        .join("deps");
    fs::create_dir_all(&cargo_deps_dir).expect("create target/debug/deps");
    assert_eq!(
        resolve_media_helper_exe_with(None, Some(&cargo_deps_dir), None),
        Some(ws_build_exe)
    );

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let non_exec = tmp.path().join("non_exec").join(bin);
        fs::create_dir_all(non_exec.parent().expect("parent")).expect("mkdir");
        fs::write(&non_exec, b"not executable").expect("write");
        let mut perms = fs::metadata(&non_exec).expect("meta").permissions();
        perms.set_mode(0o644);
        fs::set_permissions(&non_exec, perms).expect("chmod 644");
        assert_eq!(
            resolve_media_helper_exe_with(Some(non_exec.as_os_str()), None, None),
            None
        );
    }
}

#[test]
fn parse_media_helper_cameras_json_handles_valid_empty_malformed_and_virtual_ir() {
    let win_json = r#"[
        {"id":"\\\\?\\usb#vid_046d#cam1","name":"Logitech Brio","backend":"mediafoundation"},
        {"id":"\\\\?\\usb#vid_8086#ir","name":"Intel(R) IR Camera","backend":"mediafoundation"},
        {"id":"\\\\?\\usb#vid_045e#hello","name":"Windows Hello Face","backend":"mediafoundation"},
        {"id":"\\\\?\\usb#vid_046d#cam1","name":"Logitech Brio","backend":"mediafoundation"},
        {"id":"\\\\?\\usb#vid_046d#cam2","name":"Logitech Brio","backend":"mediafoundation"}
    ]"#;
    let cams = parse_media_helper_cameras_json(win_json).expect("valid Windows camera JSON");
    assert_eq!(cams, vec!["Logitech Brio", "Logitech Brio (2)"]);

    let linux_json = r#"[
        {"id":"/dev/video0","name":"Chicony USB2.0 Camera","backend":"v4l2"},
        {"id":"/dev/video2","name":"Infrared Camera","backend":"v4l2"},
        {"id":"/dev/video4","name":"USB Capture HDMI","backend":"v4l2"}
    ]"#;
    let linux_cams = parse_media_helper_cameras_json(linux_json).expect("valid Linux camera JSON");
    assert_eq!(linux_cams, vec!["/dev/video0", "/dev/video4"]);

    assert_eq!(parse_media_helper_cameras_json("[]"), Some(Vec::new()));
    assert_eq!(parse_media_helper_cameras_json("{bad json"), None);
    assert_eq!(parse_media_helper_cameras_json("123"), None);
    assert_eq!(parse_media_helper_cameras_json(""), None);
}

#[test]
fn drain_next_czmh_frame_handles_complete_partial_bad_magic_and_oversized() {
    let h264_payload = vec![0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84];
    let preview_payload = vec![0xAA; 16 * 16 * 4];

    let mut pkt1 = build_czmh_packet(1, CZMH_FLAG_IDR, 320, 240, &h264_payload);
    let pkt2 = build_czmh_packet(2, 0, 16, 16, &preview_payload);
    pkt1.extend_from_slice(&pkt2);

    // Feed byte-by-byte to verify incremental partial framing never drops or misaligns bytes.
    let mut acc = Vec::new();
    let mut decoded = Vec::new();
    for b in pkt1 {
        acc.push(b);
        while let Some(frame) = drain_next_czmh_frame(&mut acc).expect("valid frame stream") {
            decoded.push(frame);
        }
    }
    assert!(acc.is_empty());
    assert_eq!(decoded.len(), 2);

    assert_eq!(decoded[0].kind, CzmhFrameKind::H264Au);
    assert!(decoded[0].is_idr());
    assert_eq!(decoded[0].width, 320);
    assert_eq!(decoded[0].height, 240);
    assert_eq!(decoded[0].payload, h264_payload);

    assert_eq!(decoded[1].kind, CzmhFrameKind::PreviewRgba);
    assert!(!decoded[1].is_idr());
    assert_eq!(decoded[1].width, 16);
    assert_eq!(decoded[1].height, 16);
    assert_eq!(decoded[1].payload, preview_payload);

    // Invalid magic (both full and partial first byte).
    let mut bad_magic = build_czmh_packet(1, 0, 320, 240, &[1, 2, 3]);
    bad_magic[0] = b'X';
    assert!(drain_next_czmh_frame(&mut bad_magic).is_err());

    let mut bad_short = vec![b'X'];
    assert!(drain_next_czmh_frame(&mut bad_short).is_err());

    // Unknown frame kind.
    let mut bad_kind = build_czmh_packet(99, 0, 320, 240, &[1, 2, 3]);
    assert!(drain_next_czmh_frame(&mut bad_kind).is_err());

    // Oversized payload_len is rejected before reading payload bytes.
    let mut oversized = Vec::with_capacity(CZMH_HEADER_SIZE);
    oversized.extend_from_slice(b"CZMH");
    oversized.push(1);
    oversized.push(0);
    oversized.extend_from_slice(&0u16.to_le_bytes());
    oversized.extend_from_slice(&320u16.to_le_bytes());
    oversized.extend_from_slice(&240u16.to_le_bytes());
    oversized.extend_from_slice(&((CZMH_MAX_PAYLOAD_BYTES as u32) + 1).to_le_bytes());
    assert!(drain_next_czmh_frame(&mut oversized).is_err());
}

#[test]
fn live_media_helper_probe_list_cameras_and_decode_eof_when_built() {
    let manifest_dir = Path::new(env!("CARGO_MANIFEST_DIR"));
    let Some(exe) = resolve_media_helper_exe_with(None, None, Some(manifest_dir)) else {
        return;
    };

    let probe_out = Command::new(&exe)
        .arg("probe")
        .stdin(Stdio::null())
        .output()
        .expect("run helper probe");
    assert!(
        probe_out.status.success(),
        "probe failed: {}",
        String::from_utf8_lossy(&probe_out.stderr)
    );
    let probe_json: serde_json::Value =
        serde_json::from_slice(&probe_out.stdout).expect("parse probe JSON");
    assert_eq!(probe_json["version"], 1);
    assert!(probe_json["capture_backends"].is_array());
    assert!(probe_json["h264_encode"].is_string());
    assert!(probe_json["h264_decode"].is_string());

    let list_out = Command::new(&exe)
        .arg("list-cameras")
        .stdin(Stdio::null())
        .output()
        .expect("run helper list-cameras");
    assert!(
        list_out.status.success(),
        "list-cameras failed: {}",
        String::from_utf8_lossy(&list_out.stderr)
    );
    let list_text = std::str::from_utf8(&list_out.stdout).expect("utf8 list-cameras");
    assert!(
        parse_media_helper_cameras_json(list_text).is_some(),
        "list-cameras output must parse cleanly: {list_text}"
    );

    if probe_json["h264_decode"]
        .as_str()
        .is_some_and(|s| !s.is_empty() && s != "none")
    {
        let mut dec_child = Command::new(&exe)
            .args(["decode", "--width", "64", "--height", "48"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .expect("spawn helper decode");
        if let Some(mut stdin) = dec_child.stdin.take() {
            let _ = stdin.flush();
        }
        let dec_out = dec_child.wait_with_output().expect("wait helper decode");
        assert!(
            dec_out.status.success(),
            "decode EOF exit failed: {}",
            String::from_utf8_lossy(&dec_out.stderr)
        );
        assert!(dec_out.stdout.is_empty());
    }
}
