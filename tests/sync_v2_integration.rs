//! End-to-end integration tests for Sync V2 decrypt -> decompress -> normalize -> SQLite
//! persistence, V1 mobile backup security & RAII hardening, and GUI completion reporting.

use std::io::Write as _;

use aes::cipher::{BlockEncryptMut as _, KeyIvInit as _};
use flate2::write::GzEncoder;
use flate2::Compression;
use serde_json::{json, Value};
use zalo_rust::gui::{phone_sync_completion_message, sync_failure_reason_label};
use zalo_rust::history_sync::{
    decompress_v1_xz_with_limit, decrypt_and_parse_v1_backup, validate_v1_toc_path,
    verify_v1_backup_checksum, LimitedWriter, PhoneSyncProtocol, PhoneSyncReport, TempDirGuard,
    MAX_V1_BACKUP_FILES,
};
use zalo_rust::store::{MessageStore, StoredMessage, StoredThread};
use zalo_rust::sync_proto::{
    decode_sync2_message_chunk, decompress_sync_payload, normalize_sync2_message,
    normalize_v1_chat_content, sync2_message_to_stored_message,
    try_decompress_sync_payload_with_limit, ZNoiseIdMap, MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES,
};
use zalo_rust::sync_state::SyncFailureReason;
use zalo_rust::sync_v2_crypto::{
    decrypt_message_cipher, decrypt_metadata_cipher, encrypt_message_cipher,
    reseal_metadata_cipher_payload, split_sync_v2_frames, SyncCurveKeyPair,
};

const GV055_RECEIVER_IK_PRIV_HEX: &str =
    "1046031a351a98df07a10748f8b290af1456f51e5fe2c976e54a23bf5ba17a42";
const GV055_RECEIVER_EK_PRIV_HEX: &str =
    "f0edd5dbd22e2b974f28fedce80d82d70a74097aaee205ab528674b73ea55e5b";
const GV055_METADATA_CT_HEX: &str = "0a20d4ff4f2702ee6fdd2f3ec339217951a0888de8941b07898313be4d178b20238b127d31a615a2f31c9af1f1de20e5400c14bb28cd0b503144f8e528765826a4181e0a014ca78612b315c8845ece52a02910e01a7dc31457a2c285d2b032c3fc91a1b75b2033b5de7884e7f485db39f199be397937dd2700c0c7f0944255bf4256fa991fa88910b4679bf3a9144bb275479a1cf8eac29dedac8051ae230727b11a40620c5840e36513e7af7e8576ddc55a8609b6a3dbbbf92cf61907912e53c0cfb9b86ed3948e9085a0ddb4433c73b5bf62db5f6a966f2acea34f35c7fd06820702222105fd24ee78334b022be0b7975416303a90287876083e946a10e8c52de4a97a52442a355b194c4d46ecf34fe81fb0cbc15db21205a719ff6ad17472ae236457f928fdc47190afbbbd3f0cf7de944a292dc4f80025a0e705fb300138d2a1c4acf2ecd5ace201";

const OLD_HARDCODED_SYNC_BUG_MSG: &str = "Lịch sử điện thoại chưa được tải vào ứng dụng.";

fn decode_hex(s: &str) -> Vec<u8> {
    assert_eq!(s.len() % 2, 0, "hex string must have even length");
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).expect("valid hex byte"))
        .collect()
}

fn decode_hex_32(s: &str) -> [u8; 32] {
    decode_hex(s).try_into().expect("expected 32-byte hex")
}

fn encode_hex(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 2);
    for b in bytes {
        use std::fmt::Write as _;
        let _ = write!(&mut out, "{b:02x}");
    }
    out
}

fn pb_varint(out: &mut Vec<u8>, mut v: u64) {
    while v >= 0x80 {
        out.push(((v & 0x7F) | 0x80) as u8);
        v >>= 7;
    }
    out.push(v as u8);
}

fn pb_field_varint(out: &mut Vec<u8>, field: u64, v: u64) {
    pb_varint(out, field << 3);
    pb_varint(out, v);
}

fn pb_field_bytes(out: &mut Vec<u8>, field: u64, data: &[u8]) {
    pb_varint(out, (field << 3) | 2);
    pb_varint(out, data.len() as u64);
    out.extend_from_slice(data);
}

struct TestSync2Msg<'a> {
    sender_id: &'a str,
    client_id: u64,
    msg_type: i32,
    timestamp: u64,
    global_id: &'a str,
    content: &'a str,
}

fn encode_sync2_message_chunk(partition_id: &str, msgs: &[TestSync2Msg<'_>]) -> Vec<u8> {
    let mut part = Vec::new();
    pb_field_bytes(&mut part, 1, partition_id.as_bytes());
    for m in msgs {
        let mut msg = Vec::new();
        pb_field_bytes(&mut msg, 1, m.sender_id.as_bytes());
        pb_field_varint(&mut msg, 2, m.client_id);
        pb_field_varint(&mut msg, 3, 1);
        pb_field_varint(&mut msg, 4, m.msg_type as u64);
        pb_field_varint(&mut msg, 5, m.timestamp);
        pb_field_bytes(&mut msg, 6, m.global_id.as_bytes());
        pb_field_bytes(&mut msg, 7, m.content.as_bytes());
        pb_field_bytes(&mut part, 2, &msg);
    }

    let mut chunk = Vec::new();
    pb_field_varint(&mut chunk, 1, 1);
    pb_field_bytes(&mut chunk, 2, &part);
    chunk
}

fn wrap_gl_frame(payload: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(4 + payload.len());
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(payload);
    out
}

fn encrypt_v1_zdb_container(plaintext: &[u8], raw_key: &[u8]) -> Vec<u8> {
    type Aes256CbcEnc = cbc::Encryptor<aes::Aes256>;
    assert!(raw_key.len() >= 16);
    let hex_key: String = raw_key.iter().map(|b| format!("{b:02X}")).collect();
    let mut key_32 = [0u8; 32];
    key_32.copy_from_slice(&hex_key.as_bytes()[..32]);

    let iv_zero = [0u8; 16];
    let chunk_size = 65_536;
    let mut out = Vec::with_capacity(plaintext.len());
    for chunk in plaintext.chunks(chunk_size) {
        let rem = chunk.len() % 16;
        let aligned_len = chunk.len() - rem;
        let mut buf = chunk[..aligned_len].to_vec();
        let enc = Aes256CbcEnc::new((&key_32).into(), &iv_zero.into());
        enc.encrypt_padded_mut::<cipher::block_padding::NoPadding>(&mut buf, aligned_len)
            .expect("aligned block encryption succeeds");
        out.extend_from_slice(&buf);
        if rem > 0 {
            out.extend_from_slice(&chunk[aligned_len..]);
        }
    }
    out
}

fn build_v1_plaintext_container(toc_entries: &[(&str, u32)], xz_payload: &[u8]) -> Vec<u8> {
    let mut plain = Vec::new();
    plain.extend_from_slice(b"ZDB4.0\0");
    // 7 header padding bytes so n_files starts at offset 14.
    plain.extend_from_slice(&[0u8; 7]);
    plain.extend_from_slice(&(toc_entries.len() as u32).to_be_bytes());
    for (name, size) in toc_entries {
        let name_bytes = name.as_bytes();
        plain.extend_from_slice(&(name_bytes.len() as u32).to_be_bytes());
        plain.extend_from_slice(name_bytes);
        plain.extend_from_slice(&size.to_be_bytes());
    }
    plain.extend_from_slice(xz_payload);
    // Pad trailing zeros to reach >= 48 bytes and 16-byte alignment (matches real ZDB containers).
    while plain.len() < 48 || plain.len() % 16 != 0 {
        plain.push(0);
    }
    plain
}

fn compress_xz(raw: &[u8]) -> Vec<u8> {
    let mut cursor = std::io::Cursor::new(raw);
    let mut out = Vec::new();
    lzma_rs::xz_compress(&mut cursor, &mut out).expect("xz compression succeeds");
    out
}

#[test]
fn sync_v2_end_to_end_pipeline_persists_idempotently_into_memory_store() {
    let receiver_ik =
        SyncCurveKeyPair::from_private_bytes(decode_hex_32(GV055_RECEIVER_IK_PRIV_HEX));
    let receiver_ek =
        SyncCurveKeyPair::from_private_bytes(decode_hex_32(GV055_RECEIVER_EK_PRIV_HEX));
    let metadata_ct_base = decode_hex(GV055_METADATA_CT_HEX);

    // Build batchType == 2 (MetadataEmbedded) payload carrying a Zstd-compressed Sync2.Message.SyncChunk.
    let batch2_proto = encode_sync2_message_chunk(
        "group_900001",
        &[TestSync2Msg {
            sender_id: "100001",
            client_id: 1_733_200_001_001,
            msg_type: 0,
            timestamp: 1_733_200_001_000,
            global_id: "550000000001",
            content: "Xin chao tu batchType 2",
        }],
    );
    let batch2_zstd =
        zstd::encode_all(std::io::Cursor::new(&batch2_proto), 3).expect("zstd encode batch 2");
    let batch2_gl = wrap_gl_frame(&batch2_zstd);

    let sealed_metadata_ct = reseal_metadata_cipher_payload(
        &metadata_ct_base,
        &receiver_ik,
        &receiver_ek,
        &batch2_gl,
        &[0x21_u8; 12],
    )
    .expect("reseal batchType == 2 metadata payload");

    // Step 1: Decrypt MetadataEmbedded frame -> obtain session record + non-empty embedded payload.
    let (session_record, meta_pt) =
        decrypt_metadata_cipher(&sealed_metadata_ct, &receiver_ik, &receiver_ek)
            .expect("decrypt_metadata_cipher succeeds");
    assert_eq!(meta_pt, batch2_gl);

    // Build batchType == 1 (Message) frame encrypted under the derived session record.
    let batch1_proto = encode_sync2_message_chunk(
        "200002",
        &[
            TestSync2Msg {
                sender_id: "200002",
                client_id: 1_733_200_002_001,
                msg_type: 0,
                timestamp: 1_733_200_002_000,
                global_id: "550000000002",
                content: "Tin nhan den tu batchType 1",
            },
            TestSync2Msg {
                sender_id: "100001",
                client_id: 1_733_200_003_001,
                msg_type: 0,
                timestamp: 1_733_200_003_000,
                global_id: "550000000003",
                content: "Tin nhan di tu batchType 1",
            },
        ],
    );
    let batch1_zstd =
        zstd::encode_all(std::io::Cursor::new(&batch1_proto), 3).expect("zstd encode batch 1");
    let batch1_gl = wrap_gl_frame(&batch1_zstd);
    let encrypted_msg_frame =
        encrypt_message_cipher(&batch1_gl, &session_record, &[0x44_u8; 32], &[0x33_u8; 12])
            .expect("encrypt_message_cipher succeeds");

    // Step 2: Decrypt MessageCipher frame.
    let msg_pt = decrypt_message_cipher(&encrypted_msg_frame, &session_record)
        .expect("decrypt_message_cipher succeeds");
    assert_eq!(msg_pt, batch1_gl);

    // Step 3: Split Gl frames -> decompress -> decode Sync2.Message.SyncChunk -> normalize -> StoredMessage.
    let self_uid = "100001";
    let noise_map = ZNoiseIdMap::default();
    let mut stored_threads: Vec<StoredThread> = Vec::new();
    let mut stored_messages: Vec<StoredMessage> = Vec::new();

    for raw_blob in [&meta_pt, &msg_pt] {
        let frames = split_sync_v2_frames(raw_blob).expect("split_sync_v2_frames succeeds");
        assert_eq!(frames.len(), 1);
        let decompressed = decompress_sync_payload(frames[0]);
        let chunk =
            decode_sync2_message_chunk(&decompressed).expect("decode_sync2_message_chunk succeeds");
        for part in &chunk.partitions {
            let mut max_ts = 0_i64;
            let mut resolved_thread_id: Option<String> = None;
            let mut is_group = false;
            for rec in &part.messages {
                let norm = normalize_sync2_message(rec, &part.id, self_uid, &noise_map)
                    .expect("normalize_sync2_message succeeds");
                is_group = norm.is_group;
                resolved_thread_id = Some(norm.thread_id.clone());
                max_ts = max_ts.max(norm.ts);

                let stored = sync2_message_to_stored_message(
                    rec, &part.id, self_uid, "Me", "Peer", &noise_map,
                )
                .expect("sync2_message_to_stored_message succeeds");
                stored_messages.push(stored);
            }
            if let Some(tid) = resolved_thread_id {
                stored_threads.push(StoredThread {
                    thread_id: tid,
                    name: if is_group {
                        "Nhom Sync V2".to_string()
                    } else {
                        "Ban Sync V2".to_string()
                    },
                    is_group,
                    last_ts: max_ts,
                    ..StoredThread::default()
                });
            }
        }
    }

    assert_eq!(stored_threads.len(), 2);
    assert_eq!(stored_messages.len(), 3);

    // Step 4: Single-transaction persistence into in-memory SQLite store.
    let mut store = MessageStore::open(":memory:").expect("open in-memory store");
    let inserted_first = store
        .upsert_sync_batch(&stored_threads, &stored_messages)
        .expect("first upsert_sync_batch succeeds");
    // (INV-1) Initial Sync V2 batch inserts all 3 unique messages across 2 threads.
    assert_eq!(inserted_first, 3);

    let group_msgs = store
        .messages_for("g900001", 20)
        .expect("load group thread messages");
    assert_eq!(group_msgs.len(), 1);
    assert_eq!(group_msgs[0].msg_id, "550000000001");
    assert_eq!(group_msgs[0].text, "Xin chao tu batchType 2");
    assert!(group_msgs[0].is_outgoing);

    let dm_msgs = store
        .messages_for("200002", 20)
        .expect("load DM thread messages");
    assert_eq!(dm_msgs.len(), 2);
    assert_eq!(dm_msgs[0].msg_id, "550000000002");
    assert_eq!(dm_msgs[0].text, "Tin nhan den tu batchType 1");
    assert!(!dm_msgs[0].is_outgoing);
    assert_eq!(dm_msgs[1].msg_id, "550000000003");
    assert_eq!(dm_msgs[1].text, "Tin nhan di tu batchType 1");
    assert!(dm_msgs[1].is_outgoing);

    let bounds = store.thread_ts_bounds().expect("thread_ts_bounds succeeds");
    assert_eq!(
        bounds.get("g900001"),
        Some(&(1_733_200_001_000, 1_733_200_001_000))
    );
    assert_eq!(
        bounds.get("200002"),
        Some(&(1_733_200_002_000, 1_733_200_003_000))
    );

    // Step 5: Idempotent re-import of the exact same batch.
    let inserted_second = store
        .upsert_sync_batch(&stored_threads, &stored_messages)
        .expect("second upsert_sync_batch succeeds");
    // (INV-1) Re-importing an identical Sync V2 batch inserts 0 duplicates and preserves exact content.
    assert_eq!(inserted_second, 0);
    assert_eq!(store.count_messages("g900001").expect("count group"), 1);
    assert_eq!(store.count_messages("200002").expect("count DM"), 2);
    assert_eq!(
        store.messages_for("g900001", 20).expect("reload group"),
        group_msgs
    );
    assert_eq!(
        store.messages_for("200002", 20).expect("reload DM"),
        dm_msgs
    );
}

#[test]
fn decompress_sync_payload_enforces_64mib_cap_for_zstd_and_gzip() {
    assert_eq!(MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES, 64 * 1024 * 1024);
    let oversized_len = MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES + 64 * 1024;
    let zeros = vec![0u8; oversized_len];

    // Zstd zip-bomb (> 64 MiB decompressed, tiny compressed stream).
    let zstd_bomb =
        zstd::encode_all(std::io::Cursor::new(&zeros), 1).expect("encode oversized zstd");
    assert!(zstd_bomb.len() < 128 * 1024);
    let zstd_err =
        try_decompress_sync_payload_with_limit(&zstd_bomb, MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES)
            .expect_err("oversized Zstd payload must be rejected");
    // (INV-2) 64 MiB decompression cap rejects oversized Zstd payloads.
    assert!(zstd_err.contains("67108864"));

    // Gzip zip-bomb (> 64 MiB decompressed, tiny compressed stream).
    let mut gz = GzEncoder::new(Vec::new(), Compression::fast());
    gz.write_all(&zeros).expect("write oversized gzip");
    let gz_bomb = gz.finish().expect("finish oversized gzip");
    assert!(gz_bomb.len() < 1024 * 1024);
    let gz_err =
        try_decompress_sync_payload_with_limit(&gz_bomb, MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES)
            .expect_err("oversized gzip payload must be rejected");
    // (INV-2) 64 MiB decompression cap rejects oversized gzip payloads.
    assert!(gz_err.contains("67108864"));
}

#[test]
fn v1_backup_checksum_verifies_md5_and_sha256_and_rejects_tampering() {
    let payload = b"synthetic v1 backup payload for checksum verification";

    // Absent or blank checksum is skipped.
    assert!(verify_v1_backup_checksum(payload, None).is_ok());
    assert!(verify_v1_backup_checksum(payload, Some("")).is_ok());
    assert!(verify_v1_backup_checksum(payload, Some("   ")).is_ok());

    let md5_hex = {
        use md5::Digest as _;
        encode_hex(&md5::Md5::digest(payload))
    };
    let sha256_hex = {
        use sha2::Digest as _;
        encode_hex(&sha2::Sha256::digest(payload))
    };

    // (INV-2) Valid MD5 and SHA-256 hex checksums (lowercase & uppercase) pass constant-time check.
    assert!(verify_v1_backup_checksum(payload, Some(&md5_hex)).is_ok());
    assert!(verify_v1_backup_checksum(payload, Some(&md5_hex.to_uppercase())).is_ok());
    assert!(verify_v1_backup_checksum(payload, Some(&sha256_hex)).is_ok());
    assert!(verify_v1_backup_checksum(payload, Some(&sha256_hex.to_uppercase())).is_ok());

    // Tampered MD5 and SHA-256 checksums fail.
    let mut tampered_md5 = md5_hex.clone();
    tampered_md5.replace_range(0..2, if &md5_hex[0..2] == "00" { "ff" } else { "00" });
    // (INV-2) Tampered MD5 checksum is rejected.
    assert!(verify_v1_backup_checksum(payload, Some(&tampered_md5)).is_err());

    let mut tampered_sha = sha256_hex.clone();
    tampered_sha.replace_range(
        0..2,
        if &sha256_hex[0..2] == "00" {
            "ff"
        } else {
            "00"
        },
    );
    // (INV-2) Tampered SHA-256 checksum is rejected.
    assert!(verify_v1_backup_checksum(payload, Some(&tampered_sha)).is_err());

    // Malformed hex and unsupported digest lengths fail.
    assert!(verify_v1_backup_checksum(payload, Some("zzzz")).is_err());
    assert!(verify_v1_backup_checksum(payload, Some("deadbeef")).is_err());
}

#[test]
fn v1_toc_path_validation_blocks_traversal_absolute_nul_and_backslashes() {
    assert_eq!(
        validate_v1_toc_path("100001.db").expect("plain filename"),
        "100001.db"
    );
    assert_eq!(
        validate_v1_toc_path("threads/group_900001.db").expect("safe relative path"),
        "group_900001.db"
    );
    assert_eq!(validate_v1_toc_path("").expect("empty entry"), "");

    // (INV-2) Path traversal, absolute paths, NUL bytes, and backslashes are rejected.
    for bad in [
        "../escape.db",
        "dir/../../etc/passwd",
        "/etc/passwd",
        "/tmp/100001.db",
        "100001\0.db",
        "sub\\100001.db",
        "..",
        ".",
    ] {
        assert!(
            validate_v1_toc_path(bad).is_err(),
            "expected validate_v1_toc_path to reject {bad:?}"
        );
    }
}

#[test]
fn v1_xz_decompression_and_container_guards_reject_bombs_short_keys_and_bad_toc() {
    // Direct XZ decompression within limit vs over limit.
    let small_raw = b"v1 backup sqlite payload bytes".repeat(64);
    let small_xz = compress_xz(&small_raw);
    let out = decompress_v1_xz_with_limit(&small_xz, small_raw.len())
        .expect("valid XZ within limit succeeds");
    assert_eq!(out, small_raw);

    // (INV-2) XZ payload exceeding byte cap is rejected by LimitedWriter.
    assert!(decompress_v1_xz_with_limit(&small_xz, small_raw.len() - 1).is_err());
    assert!(decompress_v1_xz_with_limit(b"not an xz stream", 1024).is_err());

    let mut lw = LimitedWriter::new(4);
    lw.write_all(b"abcd").expect("exact limit write succeeds");
    assert!(lw.write_all(b"e").is_err());
    assert_eq!(lw.into_inner(), b"abcd");

    // Full decrypt_and_parse_v1_backup round-trip with valid ZDB4.0 container.
    let raw_key = [0x5A_u8; 16];
    let file_a = b"SQLITE_FAKE_FRIEND_DB";
    let file_b = b"SQLITE_FAKE_GROUP_DB";
    let mut concat = Vec::new();
    concat.extend_from_slice(file_a);
    concat.extend_from_slice(file_b);
    let xz_blob = compress_xz(&concat);

    let plain_ok = build_v1_plaintext_container(
        &[
            ("100001.db", file_a.len() as u32),
            ("group_900001.db", file_b.len() as u32),
        ],
        &xz_blob,
    );
    let crypt_ok = encrypt_v1_zdb_container(&plain_ok, &raw_key);
    let parsed = decrypt_and_parse_v1_backup(&crypt_ok, &raw_key, 1024 * 1024)
        .expect("valid ZDB4.0 container parses cleanly");
    assert_eq!(parsed.fids, vec![100_001]);
    assert_eq!(parsed.gids, vec![900_001]);
    assert_eq!(parsed.toc.len(), 2);
    assert_eq!(parsed.payload, concat);

    // (INV-2) Short decrypted key (< 16 bytes) is rejected cleanly without panicking.
    assert!(decrypt_and_parse_v1_backup(&crypt_ok, &[0x5A_u8; 15], 1024 * 1024).is_err());

    // (INV-2) Excessive TOC file count (> MAX_V1_BACKUP_FILES) is rejected.
    let mut bad_count_plain = Vec::new();
    bad_count_plain.extend_from_slice(b"ZDB4.0\0");
    bad_count_plain.extend_from_slice(&[0u8; 7]);
    bad_count_plain.extend_from_slice(&((MAX_V1_BACKUP_FILES as u32) + 1).to_be_bytes());
    while bad_count_plain.len() < 48 {
        bad_count_plain.push(0);
    }
    let bad_count_crypt = encrypt_v1_zdb_container(&bad_count_plain, &raw_key);
    assert!(decrypt_and_parse_v1_backup(&bad_count_crypt, &raw_key, 1024 * 1024).is_err());

    // (INV-2) Path traversal inside encrypted ZDB4.0 TOC is rejected.
    let traversal_plain = build_v1_plaintext_container(&[("../evil.db", 16)], &xz_blob);
    let traversal_crypt = encrypt_v1_zdb_container(&traversal_plain, &raw_key);
    assert!(decrypt_and_parse_v1_backup(&traversal_crypt, &raw_key, 1024 * 1024).is_err());

    // (INV-2) Tight decompressed cap rejects container payload over limit.
    assert!(decrypt_and_parse_v1_backup(&crypt_ok, &raw_key, 8).is_err());
}

#[test]
fn v1_temp_dir_guard_cleans_up_decrypted_files_on_early_error() {
    let leaked_path = {
        let mut captured_path = None;
        let res: anyhow::Result<()> = (|| {
            let guard = TempDirGuard::create("ctdozlite_v1_raii_test")?;
            let dir = guard.path().to_path_buf();
            std::fs::write(dir.join("100001.db"), b"sensitive decrypted db bytes")?;
            assert!(dir.exists());
            assert!(dir.join("100001.db").exists());
            captured_path = Some(dir);
            anyhow::bail!("simulated parse failure after writing decrypted db");
        })();
        assert!(res.is_err());
        captured_path.expect("guard path captured before error")
    };

    // (INV-2) TempDirGuard RAII drop always deletes temporary directory and decrypted files on error.
    assert!(
        !leaked_path.exists(),
        "TempDirGuard must remove temporary directory on early error return"
    );
}

#[test]
fn normalize_v1_chat_content_handles_video_voice_file_quote_call_oa_and_plain_text() {
    // Plain text has no extra raw_json.
    let plain = normalize_v1_chat_content(0, Some("Xin chào từ V1"), None, false);
    assert_eq!(plain.msg_type, "webchat");
    assert_eq!(plain.text, "Xin chào từ V1");
    assert!(plain.raw_json.is_empty());

    // Video (19) with href, thumb, and duration.
    let video_bin = json!({
        "href": "https://f.zdn.vn/video/demo.mp4",
        "thumb": "https://f.zdn.vn/video/thumb.jpg",
        "duration": 42
    })
    .to_string();
    let video = normalize_v1_chat_content(19, None, Some(video_bin.as_bytes()), false);
    assert_eq!(video.msg_type, "chat.video.msg");
    assert_eq!(video.text, "[Video]");
    let video_meta: Value = serde_json::from_str(&video.raw_json).expect("video raw_json");
    assert_eq!(video_meta["link_url"], "https://f.zdn.vn/video/demo.mp4");
    assert_eq!(video_meta["link_thumb"], "https://f.zdn.vn/video/thumb.jpg");
    assert_eq!(video_meta["duration"], 42);

    // Voice (6).
    let voice_bin = json!({
        "href": "https://f.zdn.vn/voice/clip.m4a",
        "duration": 15
    })
    .to_string();
    let voice = normalize_v1_chat_content(6, None, Some(voice_bin.as_bytes()), false);
    assert_eq!(voice.msg_type, "chat.voice");
    assert_eq!(voice.text, "[Tin nhắn thoại]");
    let voice_meta: Value = serde_json::from_str(&voice.raw_json).expect("voice raw_json");
    assert_eq!(voice_meta["link_url"], "https://f.zdn.vn/voice/clip.m4a");
    assert_eq!(voice_meta["duration"], 15);

    // File (22) appends missing fileExt from params.
    let file_bin = json!({
        "href": "https://f.zdn.vn/file/report",
        "title": "bao_cao_q4",
        "params": "{\"fileExt\":\"pdf\"}"
    })
    .to_string();
    let file = normalize_v1_chat_content(22, None, Some(file_bin.as_bytes()), false);
    assert_eq!(file.msg_type, "share.file");
    assert_eq!(file.text, "[Tập tin] bao_cao_q4.pdf");
    let file_meta: Value = serde_json::from_str(&file.raw_json).expect("file raw_json");
    assert_eq!(file_meta["link_title"], "bao_cao_q4.pdf");

    // Quote reply metadata in BinNet.
    let quote_bin = json!({
        "quote": {
            "globalMsgId": "778899",
            "fromD": "Minh",
            "msg": "Hẹn 8 giờ nhé"
        }
    })
    .to_string();
    let quote = normalize_v1_chat_content(0, Some("OK bạn"), Some(quote_bin.as_bytes()), true);
    assert_eq!(quote.text, "OK bạn");
    let quote_meta: Value = serde_json::from_str(&quote.raw_json).expect("quote raw_json");
    assert_eq!(quote_meta["reply_to_id"], "778899");
    assert_eq!(quote_meta["reply_to_sender"], "Minh");
    assert_eq!(quote_meta["reply_to_text"], "Hẹn 8 giờ nhé");

    // Call bubble.
    let call_bin = json!({
        "action": "recommened.calltime",
        "params": "{\"callType\":2,\"duration\":125}"
    })
    .to_string();
    let call = normalize_v1_chat_content(0, None, Some(call_bin.as_bytes()), true);
    assert_eq!(call.msg_type, "chat.ecall");
    let call_meta: Value = serde_json::from_str(&call.raw_json).expect("call raw_json");
    assert_eq!(call_meta["call_bubble"], true);

    // OA message (15).
    let oa_bin = json!({
        "title": "Thông báo giao hàng",
        "description": "Đơn hàng #1234 đang được giao",
        "href": "https://oa.zalo.me/track/1234"
    })
    .to_string();
    let oa = normalize_v1_chat_content(15, None, Some(oa_bin.as_bytes()), false);
    assert_eq!(oa.msg_type, "chat.list.action");
    assert!(!oa.text.is_empty());
    let oa_meta: Value = serde_json::from_str(&oa.raw_json).expect("oa raw_json");
    assert_eq!(oa_meta["link_title"], "Thông báo giao hàng");
}

#[test]
fn phone_sync_completion_message_and_failure_labels_cover_all_outcomes() {
    // Sync V2 success with phone + cloud + discovered conversations.
    let v2_full = PhoneSyncReport {
        protocol: PhoneSyncProtocol::V2,
        added: 120,
        phone_added: 100,
        cloud_added: 20,
        active_threads: 15,
        conversations_discovered: 18,
        ..PhoneSyncReport::default()
    };
    let msg_v2 = phone_sync_completion_message(&v2_full, false, None);
    // (INV-3) Sync V2 success reports accurate counts and never shows the old hardcoded failure bug.
    assert!(msg_v2.contains("Sync V2"));
    assert!(msg_v2.contains("100 tin mới từ điện thoại"));
    assert!(msg_v2.contains("20 tin từ Cloud/Nhóm"));
    assert!(msg_v2.contains("phát hiện 18 hội thoại"));
    assert!(!msg_v2.contains(OLD_HARDCODED_SYNC_BUG_MSG));

    // Sync V1 fallback success.
    let v1_ok = PhoneSyncReport {
        protocol: PhoneSyncProtocol::V1,
        added: 45,
        phone_added: 45,
        cloud_added: 0,
        active_threads: 6,
        ..PhoneSyncReport::default()
    };
    let msg_v1 = phone_sync_completion_message(&v1_ok, false, None);
    // (INV-3) Sync V1 fallback reports accurate phone count without the old hardcoded bug string.
    assert!(msg_v1.contains("Sync V1"));
    assert!(msg_v1.contains("45 tin mới từ điện thoại"));
    assert!(!msg_v1.contains(OLD_HARDCODED_SYNC_BUG_MSG));

    // Sync V2 confirmed with 0 new messages (up to date).
    let up_to_date = PhoneSyncReport {
        protocol: PhoneSyncProtocol::V2,
        active_threads: 10,
        conversations_discovered: 10,
        ..PhoneSyncReport::default()
    };
    let msg_up_to_date = phone_sync_completion_message(&up_to_date, false, None);
    // (INV-3) 0-new-messages confirmation distinguishes up-to-date from failure.
    assert!(msg_up_to_date.contains("Sync V2"));
    assert!(msg_up_to_date.contains("điện thoại đã xác nhận"));
    assert!(msg_up_to_date.contains("không có tin nhắn mới"));
    assert!(!msg_up_to_date.contains(OLD_HARDCODED_SYNC_BUG_MSG));

    // Cancelled (0 saved vs partial saved).
    let msg_cancel_empty = phone_sync_completion_message(&PhoneSyncReport::default(), true, None);
    assert!(msg_cancel_empty.contains("Đã hủy đồng bộ"));

    let partial_cancel = PhoneSyncReport {
        protocol: PhoneSyncProtocol::V2,
        added: 12,
        phone_added: 10,
        cloud_added: 2,
        active_threads: 3,
        failure_reason: Some(SyncFailureReason::UserCancelled),
        ..PhoneSyncReport::default()
    };
    let msg_cancel_partial = phone_sync_completion_message(&partial_cancel, false, None);
    assert!(msg_cancel_partial.contains("Đã dừng đồng bộ"));
    assert!(msg_cancel_partial.contains("10 tin từ điện thoại"));
    assert!(msg_cancel_partial.contains("2 tin từ Cloud/Nhóm"));

    // All typed SyncFailureReason variants produce clear Vietnamese diagnostics.
    let reasons = [
        (SyncFailureReason::ConnectTimeout, "kết nối"),
        (SyncFailureReason::BatchTimeout, "gói dữ liệu"),
        (SyncFailureReason::WakeupTimeout, "thức dậy"),
        (SyncFailureReason::SessionRecordTimeout, "khóa phiên"),
        (SyncFailureReason::UserRejected, "từ chối"),
        (SyncFailureReason::UserCancelled, "hủy"),
        (SyncFailureReason::MobileBusy, "bận"),
        (SyncFailureReason::MobileLowStorage, "dung lượng"),
        (SyncFailureReason::MobileLogout, "đăng xuất"),
        (SyncFailureReason::SocketClosed, "WebSocket"),
        (SyncFailureReason::ProtocolError(211), "211"),
        (SyncFailureReason::CryptoError, "giải mã"),
    ];
    for (reason, expected_substr) in &reasons {
        let label = sync_failure_reason_label(reason);
        assert!(
            label.contains(expected_substr),
            "label for {reason:?} should contain {expected_substr:?}, got {label:?}"
        );
        if !matches!(reason, SyncFailureReason::UserCancelled) {
            let report = PhoneSyncReport {
                protocol: PhoneSyncProtocol::CloudOnly,
                failure_reason: Some(reason.clone()),
                ..PhoneSyncReport::default()
            };
            let completion = phone_sync_completion_message(&report, false, None);
            assert!(
                completion.contains(&label),
                "completion for {reason:?} should include its Vietnamese label"
            );
        }
    }

    // CloudOnly error fallback with partial cloud messages vs total failure.
    let cloud_partial_err = PhoneSyncReport {
        protocol: PhoneSyncProtocol::CloudOnly,
        added: 7,
        cloud_added: 7,
        active_threads: 2,
        error: Some("Không nhận được phản hồi".to_string()),
        ..PhoneSyncReport::default()
    };
    let msg_cloud_partial = phone_sync_completion_message(&cloud_partial_err, false, None);
    assert!(msg_cloud_partial.contains("7 tin mới từ Cloud/Nhóm"));
    assert!(msg_cloud_partial.contains("Không nhận được phản hồi"));

    let msg_cloud_fail = phone_sync_completion_message(
        &PhoneSyncReport::default(),
        false,
        Some("Mất kết nối máy chủ"),
    );
    assert!(msg_cloud_fail.contains("Đồng bộ thất bại"));
    assert!(msg_cloud_fail.contains("Mất kết nối máy chủ"));
}

static SYNC_GLOBAL_STATE_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[test]
fn publish_v2_session_rejects_stale_reset_and_account_switch() {
    let _guard = SYNC_GLOBAL_STATE_TEST_LOCK
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    use zalo_rust::account_manager::{account_epoch, set_active_uin};
    use zalo_rust::history_sync::{
        current_v2_session_generation, has_current_v2_session, publish_v2_session_if_current,
        reset_for_account_switch,
    };

    // Synchronized publication rejects stale writes after reset_for_account_switch()
    // for both legacy (sync_id = None) and typed (sync_id = Some) paths.
    set_active_uin("test_acct_a");
    reset_for_account_switch();
    let origin_epoch = account_epoch();
    let origin_gen = current_v2_session_generation();

    reset_for_account_switch();
    assert!(
        !publish_v2_session_if_current(
            "test_acct_a",
            origin_epoch,
            origin_gen,
            None,
            b"stale_legacy_record",
        ),
        "legacy publish after reset_for_account_switch must be rejected"
    );
    assert!(!has_current_v2_session());

    assert!(
        !publish_v2_session_if_current(
            "test_acct_a",
            origin_epoch,
            origin_gen,
            Some("sync-stale"),
            b"stale_typed_record",
        ),
        "typed publish after reset_for_account_switch must be rejected"
    );
    assert!(!has_current_v2_session());

    // Account switch also rejects stale publication even if generation wasn't bumped yet.
    let gen_before_switch = current_v2_session_generation();
    let epoch_before_switch = account_epoch();
    set_active_uin("test_acct_b");
    assert!(
        !publish_v2_session_if_current(
            "test_acct_a",
            epoch_before_switch,
            gen_before_switch,
            None,
            b"wrong_account_record",
        ),
        "publish from previous account epoch must be rejected"
    );
    assert!(!has_current_v2_session());

    // Valid legacy publish succeeds for current account & generation.
    let current_epoch = account_epoch();
    let current_gen = current_v2_session_generation();
    assert!(publish_v2_session_if_current(
        "test_acct_b",
        current_epoch,
        current_gen,
        None,
        b"fresh_record",
    ));
    assert!(has_current_v2_session());
    reset_for_account_switch();
}

#[test]
fn committed_phone_imports_for_run_excludes_prior_counts_on_cloud_only() {
    let _guard = SYNC_GLOBAL_STATE_TEST_LOCK
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    use zalo_rust::history_sync::{
        add_sync_v2_imported_count, committed_phone_imports_for_run, reset_for_account_switch,
    };

    reset_for_account_switch();
    let _ = add_sync_v2_imported_count(42);
    assert_eq!(committed_phone_imports_for_run(true), 42);
    assert_eq!(committed_phone_imports_for_run(false), 0);
    reset_for_account_switch();
}
