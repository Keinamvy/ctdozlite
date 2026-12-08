//! Protocol, protobuf, normalizer, URL allowlist, and state-machine regression tests
//! for Phone Sync V2 (`GV-056`, `GV-057`, `GV-064`, `GV-065`, `GV-067`).

use std::collections::HashSet;
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use zalo_rust::chat::{
    build_confirm_sync_msg_body, build_decrypt_global_noise_ids_body,
    build_sync_media_actions_body, build_sync_v2_payload_from_parts, build_znoise_ids_body,
    extract_sync_control_events_v2, parse_decrypt_global_noise_ids_response, parse_znoise_response,
    Sync2QuerySpec, Sync2RequestType, SyncControlEventV2, SYNC2_DEFAULT_BATCH_SIZE,
    SYNC2_MAX_QUERIES_PER_REQUEST, SYNC2_MAX_TS_RANGE_END, SYNC2_PRIORITY_HIGH,
    SYNC2_PRIORITY_NORMAL,
};
use zalo_rust::endpoints::{
    is_trusted_zalo_cookie_host, is_trusted_zalo_download_url, service, AUTH, SYNC_ACTION,
};
use zalo_rust::session::Session;
use zalo_rust::socket::{
    build_mobile_wakeup_body, build_sync_ack_delete_body, build_sync_request_body,
    clear_pending_sync_ack_waiters, complete_sync_ack_from_payload, decode_frame, encode_frame,
    next_sync_req_id, register_sync_ack_waiter, WsSyncAck, WsSyncAckError, CMD_SYNC_ACK_DELETE,
    CMD_SYNC_MOBILE_WAKE_UP, CMD_SYNC_REQUEST, SYNC_DISPOSE_SUCCESS,
};
use zalo_rust::sync_proto::{
    backfill_sync2_partition_quotes, decode_sync2_conversation_chunk, decode_sync2_message_chunk,
    map_sync2_msg_type, normalize_mention_uid, normalize_sync2_conv_id,
    normalize_sync2_conversation, normalize_sync2_message, parse_partition_conv_id,
    sync2_message_to_stored_message, try_decompress_sync_payload_with_limit, ConvType, Sync2Attach,
    Sync2ConversationRecord, Sync2Mention, Sync2MessageRecord, Sync2MetaData, Sync2MsgType,
    Sync2Quote, ZNoiseIdMap, MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES,
};
use zalo_rust::sync_state::{
    compute_resumed_batch_wait_ms, BatchWaitKind, BatchWaitTimer, SyncFailureReason,
    SyncSessionOptions, SyncSessionRegistry, SyncSessionStep, SyncV2SessionState,
    BATCH_TYPE_MESSAGE, BATCH_TYPE_METADATA_EMBEDDED, SYNC_BATCH_TIMEOUT_MS,
    SYNC_IDLE_RESUME_FLOOR_MS, SYNC_V2_FALLBACK_ERR_1034, SYNC_V2_FALLBACK_ERR_211,
};
use zalo_rust::sync_v2_crypto::{split_sync_v2_frames, SyncCurveKeyPair};

const GV056_MSG_GL_FRAME_HEX: &str = "5400000028b52ffd04583d0200c4030801124a0a0c67726f75705f393030303031123a0a063110e9ef94d6b8321801200128e8320c353530313a1058696e206368616f2053796e63205632030038d25cee6f5b9a86a13811";
const GV056_CONV_CHUNK_ZSTD_HEX: &str = "28b52ffd04589101000801122e0a0c67726f75705f3930303030311002180120e8ef94d6b8322a0c35353030303030303030303130e9ef94d6b8323c37f1ed";
const GV067_MSG_GL_FRAME_HEX: &str = "fe01000028b52ffd04588d0f00261b684510adb60d2f5da3327f8f004a118098aa2a5755bf730478b04b3269d5fe0adfe26691ed51650dd24ddfd1329330b2a4a4bbaee8e5d5a1a03ac99e91ff9cc24d2a6482cdf60f5500520056001b73ac5bbc4989a5264543b17a626da7774fa6b65a0855af153023ac0d0c092ad384a8f0d6ede7237710e8cd6df136759610a05e2aa88b95999193955a565e4e501e0ba9a0f2504a2908c9d5fbea9d213720aa8811d7b3fa45d367a5961517139c6af414befec703717f1102b93f4e009c8c46d56bc74b30deb920eed9938b696eeb746a88f78e07641d2fc1b0b617d7886620f53beef2c59f8032c83cf571e772851711f8dd031145b5e900418a7cd764cb3d34490e2940bbc2b064c9f0c3826a74c1afd7e740fbf3a28c4b3323278661188631241289d2c09857bf9c671dfa00d9dc3fcb372264446208b84d9dbb45a548293cc494a02fd6e81d7cfd1e1668566a6151c1601d50492950a17cd6f3c0910badd31ceb76a7a366b7e791f960ba463fe17ef84506de446710c6dd8d0eee72fa7adedeee47c99841460d5af76d8ca37a90e8066b62b9c0218aa81a9070707fdd24031f0048cbd8ec2a024ed25ea4b092f02b682c1c6a6a18fa22defca10ce28fb4cb1d30c61235b8dd1b31ab4520326444f4569d38af00e980256aa52164b4014b4e9f6f40cbc011b2728e8bfc7a95317f96a900";

fn decode_hex(s: &str) -> Vec<u8> {
    assert_eq!(s.len() % 2, 0);
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).expect("valid hex"))
        .collect()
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

fn encode_test_message_chunk(
    partition_id: &str,
    msg_type: i32,
    global_id: &str,
    content: &str,
) -> Vec<u8> {
    let mut msg = Vec::new();
    pb_field_bytes(&mut msg, 1, b"200002");
    pb_field_varint(&mut msg, 2, 1_733_200_000_001);
    pb_field_varint(&mut msg, 3, 1);
    pb_field_varint(&mut msg, 4, msg_type as u64);
    pb_field_varint(&mut msg, 5, 1_733_200_000_000);
    pb_field_bytes(&mut msg, 6, global_id.as_bytes());
    pb_field_bytes(&mut msg, 7, content.as_bytes());

    let mut part = Vec::new();
    pb_field_bytes(&mut part, 1, partition_id.as_bytes());
    pb_field_bytes(&mut part, 2, &msg);

    let mut chunk = Vec::new();
    pb_field_varint(&mut chunk, 1, 1);
    pb_field_bytes(&mut chunk, 2, &part);
    chunk
}

fn sample_msg(msg_type: i32, content: &str, meta: Option<Sync2MetaData>) -> Sync2MessageRecord {
    Sync2MessageRecord {
        sender_id: "200002".to_string(),
        client_id: 1_733_200_001_001,
        msg_status: 1,
        msg_type,
        timestamp: 1_733_200_001_000,
        global_id: "550001".to_string(),
        content: content.to_string(),
        meta,
    }
}

#[test]
fn gv056_and_gv067_chunks_decode_and_normalize_accurately() {
    // GV-056 message chunk.
    let msg_blob = decode_hex(GV056_MSG_GL_FRAME_HEX);
    let frames = split_sync_v2_frames(&msg_blob).expect("GV-056 frame split");
    let raw_msg_proto =
        try_decompress_sync_payload_with_limit(frames[0], MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES)
            .expect("GV-056 zstd decompress");
    let msg_chunk = decode_sync2_message_chunk(&raw_msg_proto).expect("GV-056 message decode");
    // (INV-3) GV-056 Sync2.Message.SyncChunk decodes exact partition, sender, IDs, and content.
    assert_eq!(msg_chunk.partitions.len(), 1);
    assert_eq!(msg_chunk.partitions[0].id, "group_900001");
    assert_eq!(msg_chunk.partitions[0].messages.len(), 1);
    let m0 = &msg_chunk.partitions[0].messages[0];
    assert_eq!(m0.sender_id, "100001");
    assert_eq!(m0.client_id, 1_733_200_001_001);
    assert_eq!(m0.global_id, "550000000001");
    assert_eq!(m0.timestamp, 1_733_200_001_000);
    assert_eq!(m0.content, "Xin chao Sync V2");

    // GV-056 conversation chunk.
    let conv_zstd = decode_hex(GV056_CONV_CHUNK_ZSTD_HEX);
    let raw_conv_proto =
        try_decompress_sync_payload_with_limit(&conv_zstd, MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES)
            .expect("GV-056 conv zstd decompress");
    let conv_chunk = decode_sync2_conversation_chunk(&raw_conv_proto).expect("GV-056 conv decode");
    assert_eq!(conv_chunk.conversations.len(), 1);
    let c0 = &conv_chunk.conversations[0];
    assert_eq!(c0.conv_id, "group_900001");
    assert_eq!(c0.conv_type_enum(), ConvType::Group);
    assert_eq!(c0.last_global_id, "550000000001");
    let norm_conv = normalize_sync2_conversation(c0, &ZNoiseIdMap::default())
        .expect("canonical group conversation normalizes");
    assert_eq!(norm_conv.thread_id, "g900001");
    assert!(norm_conv.is_group);

    // GV-067 multi-partition, multi-message chunk.
    let gv067_blob = decode_hex(GV067_MSG_GL_FRAME_HEX);
    let gv067_frames = split_sync_v2_frames(&gv067_blob).expect("GV-067 frame split");
    let raw_gv067 = try_decompress_sync_payload_with_limit(
        gv067_frames[0],
        MAX_SYNC_PAYLOAD_DECOMPRESSED_BYTES,
    )
    .expect("GV-067 zstd decompress");
    assert_eq!(raw_gv067.len(), 695);
    let chunk67 = decode_sync2_message_chunk(&raw_gv067).expect("GV-067 message decode");
    // (INV-3) GV-067 multi-partition chunk preserves partition count, message types, quote, property, and mention.
    assert_eq!(chunk67.partitions.len(), 2);
    assert_eq!(chunk67.partitions[0].id, "oneone_700001");
    assert_eq!(chunk67.partitions[0].messages.len(), 3);
    assert_eq!(chunk67.partitions[1].id, "group_900001");
    assert_eq!(chunk67.partitions[1].messages.len(), 2);

    let noise = ZNoiseIdMap::default();
    let p0_m0 = normalize_sync2_message(
        &chunk67.partitions[0].messages[0],
        &chunk67.partitions[0].id,
        "100001",
        &noise,
    )
    .expect("5501 normalizes");
    assert_eq!(p0_m0.thread_id, "700001");
    assert!(!p0_m0.is_group);
    assert_eq!(p0_m0.msg_type, "webchat");
    assert_eq!(p0_m0.content, json!("Xin chao multi-batch"));

    let p0_m1 = normalize_sync2_message(
        &chunk67.partitions[0].messages[1],
        &chunk67.partitions[0].id,
        "100001",
        &noise,
    )
    .expect("5502 normalizes");
    assert_eq!(p0_m1.msg_type, "chat.photo");
    assert_eq!(
        p0_m1
            .quote
            .as_ref()
            .and_then(|q| q.partial_quote.as_deref()),
        Some("partial-snippet")
    );
    assert!(p0_m1.property.is_some());
    assert_eq!(p0_m1.mentions.first().map(|m| m.len), Some(4));

    let p0_m2 = normalize_sync2_message(
        &chunk67.partitions[0].messages[2],
        &chunk67.partitions[0].id,
        "100001",
        &noise,
    )
    .expect("5503 normalizes");
    assert_eq!(p0_m2.msg_type, "chat.sticker");

    let p1_m0 = normalize_sync2_message(
        &chunk67.partitions[1].messages[0],
        &chunk67.partitions[1].id,
        "100001",
        &noise,
    )
    .expect("5504 normalizes");
    assert_eq!(p1_m0.thread_id, "g900001");
    assert!(p1_m0.is_group);
    assert_eq!(p1_m0.msg_type, "chat.recommended");

    let p1_m1 = normalize_sync2_message(
        &chunk67.partitions[1].messages[1],
        &chunk67.partitions[1].id,
        "100001",
        &noise,
    )
    .expect("5505 normalizes");
    assert_eq!(p1_m1.msg_type, "chat.undo");
}

#[test]
fn all_21_xi_types_decode_and_normalize_with_special_cases() {
    let all_xi: &[(i32, &str)] = &[
        (0, "webchat"),
        (2, "chat.doodle"),
        (3, "chat.photo"),
        (4, "chat.photo"),
        (6, "chat.voice"),
        (10, "chat.sticker"),
        (12, "chat.recommended"),
        (15, "chat.list.action"),
        (18, "chat.location.new"),
        (19, "chat.video.msg"),
        (20, "chat.system"),
        (21, "chat.ecard"),
        (22, "share.file"),
        (23, "chat.gif"),
        (24, "chat.webcontent"),
        (25, "chat.video.live.msg"),
        (26, "group.poll"),
        (31, "chat.photo"),
        (33, "chat.delete"),
        (36, "chat.undo"),
        (53, "chat.webcontent.v2"),
    ];

    let mut noise = ZNoiseIdMap::default();
    noise.insert_pair("300003", "NOISEDCONTACTUSERID0000000000001");
    noise.insert_pair("400004", "NOISEDUNDOSENDERUID0000000000002");

    // (INV-3) Every documented Sync2 xi discriminant decodes from protobuf and maps to its ji wire type.
    for &(xi, expected_wire) in all_xi {
        assert_eq!(map_sync2_msg_type(xi), Some(expected_wire));
        assert_eq!(
            Sync2MsgType::from_i32(xi).map(Sync2MsgType::to_wire_type),
            Some(expected_wire)
        );
        let raw_pb = encode_test_message_chunk("oneone_700001", xi, "90001", "hello");
        let chunk = decode_sync2_message_chunk(&raw_pb).expect("protobuf decode");
        assert_eq!(chunk.partitions[0].messages[0].msg_type, xi);

        let mut rec = chunk.partitions[0].messages[0].clone();
        if xi == 24 {
            rec.meta = Some(Sync2MetaData {
                attachs: vec![Sync2Attach {
                    params: Some(r#"{"pcItem":{"title":"card"}}"#.to_string()),
                    ..Default::default()
                }],
                ..Default::default()
            });
        }
        let norm = normalize_sync2_message(&rec, "oneone_700001", "100001", &noise)
            .unwrap_or_else(|| panic!("xi={xi} must normalize"));
        assert_eq!(norm.msg_type, expected_wire);
        assert_eq!(norm.raw_msg_type, xi);
    }
    assert_eq!(map_sync2_msg_type(999), None);

    // Text (xi=0) with action=="rtf" preserves attachment object and falls back to rec.content for title.
    let rtf_rec = sample_msg(
        0,
        "Rich text body",
        Some(Sync2MetaData {
            attachs: vec![Sync2Attach {
                action: Some("rtf".to_string()),
                params: Some(r#"{"styles":[{"start":0,"len":4}]}"#.to_string()),
                ..Default::default()
            }],
            ..Default::default()
        }),
    );
    let rtf_norm = normalize_sync2_message(&rtf_rec, "oneone_700001", "100001", &noise)
        .expect("rtf normalizes");
    assert_eq!(rtf_norm.content["action"], json!("rtf"));
    assert_eq!(rtf_norm.content["title"], json!("Rich text body"));

    // Contact (xi=12) remaps params noised ID for recommened.user / recommended.vip.
    let contact_rec = sample_msg(
        12,
        "",
        Some(Sync2MetaData {
            attachs: vec![Sync2Attach {
                action: Some("recommened.user".to_string()),
                params: Some("NOISEDCONTACTUSERID0000000000001".to_string()),
                title: Some("Alice".to_string()),
                ..Default::default()
            }],
            ..Default::default()
        }),
    );
    let contact_norm = normalize_sync2_message(&contact_rec, "oneone_700001", "100001", &noise)
        .expect("contact normalizes");
    // (INV-3) Contact card params UID is remapped from global noised ID to canonical local UID.
    assert_eq!(contact_norm.content["params"], json!("300003"));

    // Undo (xi=36) extracts highLightsV2[0].uid -> uid_sender_del and rewrites wire type to chat.delete.everyone.
    let undo_rec = sample_msg(
        36,
        "",
        Some(Sync2MetaData {
            attachs: vec![Sync2Attach {
                params: Some(
                    json!({
                        "custom_message": json!({
                            "highLightsV2": [{"uid": "NOISEDUNDOSENDERUID0000000000002"}]
                        }).to_string()
                    })
                    .to_string(),
                ),
                ..Default::default()
            }],
            ..Default::default()
        }),
    );
    let undo_norm = normalize_sync2_message(&undo_rec, "group_900001", "100001", &noise)
        .expect("undo normalizes");
    assert_eq!(undo_norm.msg_type, "chat.delete.everyone");
    assert_eq!(undo_norm.uid_sender_del.as_deref(), Some("400004"));

    // Webcontent (xi=24) without pcItem is dropped.
    let web_no_pc = sample_msg(
        24,
        "",
        Some(Sync2MetaData {
            attachs: vec![Sync2Attach {
                params: Some(r#"{"mobileOnly":true}"#.to_string()),
                ..Default::default()
            }],
            ..Default::default()
        }),
    );
    assert!(normalize_sync2_message(&web_no_pc, "oneone_700001", "100001", &noise).is_none());

    // WebcontentV2 (xi=53) preserves zinstant_msg, zinstant_data, and action.
    let web_v2 = sample_msg(
        53,
        "",
        Some(Sync2MetaData {
            attachs: vec![Sync2Attach {
                action: Some("zinstant.open".to_string()),
                zinstant_msg: Some("{\"template\":\"v2\"}".to_string()),
                zinstant_data: Some("{\"k\":\"v\"}".to_string()),
                ..Default::default()
            }],
            ..Default::default()
        }),
    );
    let web_v2_norm = normalize_sync2_message(&web_v2, "oneone_700001", "100001", &noise)
        .expect("webcontent v2 normalizes");
    assert_eq!(web_v2_norm.msg_type, "chat.webcontent.v2");
    assert_eq!(
        web_v2_norm.content["zinstant_msg"],
        json!("{\"template\":\"v2\"}")
    );
    assert_eq!(web_v2_norm.content["zinstant_data"], json!("{\"k\":\"v\"}"));
    assert_eq!(web_v2_norm.content["action"], json!("zinstant.open"));

    // Mentions preserve "-1" (@All) verbatim while resolving noised UIDs.
    assert_eq!(normalize_mention_uid("-1", &noise), "-1");
    assert_eq!(
        normalize_mention_uid("NOISEDCONTACTUSERID0000000000001", &noise),
        "300003"
    );
    let mention_rec = sample_msg(
        0,
        "@All @Alice",
        Some(Sync2MetaData {
            mentions: vec![
                Sync2Mention {
                    uid: "-1".to_string(),
                    pos: 0,
                    len: 4,
                    mention_type: 1,
                },
                Sync2Mention {
                    uid: "NOISEDCONTACTUSERID0000000000001".to_string(),
                    pos: 5,
                    len: 6,
                    mention_type: 0,
                },
            ],
            ..Default::default()
        }),
    );
    let mention_norm = normalize_sync2_message(&mention_rec, "group_900001", "100001", &noise)
        .expect("mention message normalizes");
    // (INV-3) Mention "-1" (@All) is preserved verbatim alongside resolved noise UIDs.
    assert_eq!(mention_norm.mentions[0].uid, "-1");
    assert_eq!(mention_norm.mentions[1].uid, "300003");
}

#[test]
fn quote_backfill_resolves_empty_reply_text_within_partition() {
    let noise = ZNoiseIdMap::default();
    let target = Sync2MessageRecord {
        sender_id: "200002".to_string(),
        client_id: 88001,
        msg_status: 1,
        msg_type: 0,
        timestamp: 1_733_200_000_100,
        global_id: "77001".to_string(),
        content: "Original quoted text".to_string(),
        meta: None,
    };
    let reply = Sync2MessageRecord {
        sender_id: "100001".to_string(),
        client_id: 88002,
        msg_status: 1,
        msg_type: 0,
        timestamp: 1_733_200_000_200,
        global_id: "77002".to_string(),
        content: "Replying now".to_string(),
        meta: Some(Sync2MetaData {
            quote: Some(Sync2Quote {
                owner_id: "200002".to_string(),
                global_msg_id: "77001".to_string(),
                cli_msg_id: 88001,
                msg: String::new(),
                ..Default::default()
            }),
            ..Default::default()
        }),
    };
    let sm_target =
        sync2_message_to_stored_message(&target, "oneone_200002", "100001", "Me", "Bob", &noise)
            .expect("target stored message");
    let sm_reply =
        sync2_message_to_stored_message(&reply, "oneone_200002", "100001", "Me", "Bob", &noise)
            .expect("reply stored message");
    let mut batch = vec![(sm_target, 88001), (sm_reply, 88002)];
    backfill_sync2_partition_quotes(&mut batch, None);

    let reply_raw: Value =
        serde_json::from_str(&batch[1].0.raw_json).expect("reply raw_json is valid JSON");
    // (INV-3) Partition quote backfill populates empty reply_to_text from target message.
    assert_eq!(reply_raw["reply_to_text"], json!("Original quoted text"));
}

#[test]
fn gv065_drops_unresolved_base32_global_noised_ids_and_resolves_mapped_ones() {
    let empty_map = ZNoiseIdMap::default();
    let unresolved_1_to_1 = "SI3CK9AF63A7AJAI2BO5GLABA8IAQQ80";
    let unresolved_group = "gK83N04RPFH5K6UOE4IMFHCRK2BJ0CBG0";

    // (INV-4) Unresolved base32 globalNoisedId values never create phantom threads.
    assert_eq!(
        normalize_sync2_conv_id(unresolved_1_to_1, Some(1), &empty_map),
        None
    );
    assert_eq!(
        normalize_sync2_conv_id(unresolved_group, Some(2), &empty_map),
        None
    );
    assert_eq!(
        parse_partition_conv_id(&format!("oneone/{unresolved_1_to_1}"), &empty_map),
        None
    );
    assert_eq!(
        parse_partition_conv_id(&format!("group/{unresolved_group}"), &empty_map),
        None
    );

    let unmapped_conv = Sync2ConversationRecord {
        conv_id: unresolved_1_to_1.to_string(),
        conv_type: 1,
        responded_by_me: true,
        last_ts: 1_733_200_000_000,
        last_global_id: "9001".to_string(),
        last_client_id: 9001,
    };
    assert!(normalize_sync2_conversation(&unmapped_conv, &empty_map).is_none());
    let unmapped_msg = sample_msg(0, "hello", None);
    assert!(
        normalize_sync2_message(&unmapped_msg, unresolved_1_to_1, "100001", &empty_map).is_none()
    );

    let mut resolved_map = ZNoiseIdMap::default();
    resolved_map.insert_pair("2227094117515267641", unresolved_1_to_1);
    resolved_map.insert_pair("g900001", "K83N04RPFH5K6UOE4IMFHCRK2BJ0CBG0");

    // (INV-4) Mapped globalNoisedId values resolve to canonical numeric / g<gid> thread IDs.
    assert_eq!(
        normalize_sync2_conv_id(unresolved_1_to_1, Some(1), &resolved_map),
        Some(("2227094117515267641".to_string(), false))
    );
    assert_eq!(
        normalize_sync2_conv_id(unresolved_group, Some(2), &resolved_map),
        Some(("g900001".to_string(), true))
    );
    let mapped_conv = normalize_sync2_conversation(&unmapped_conv, &resolved_map)
        .expect("mapped conversation normalizes");
    assert_eq!(mapped_conv.thread_id, "2227094117515267641");
    assert!(!mapped_conv.is_group);
}

#[test]
fn ws_590_591_592_framing_req_id_uniqueness_and_http_sync_payload_builders() {
    // WS 590 / 591 nested { data, reqId } vs 592 flat { syncId, toDevice: 0, reqId }.
    let sync_id = "SyncIdGoldenVector00000000000001";
    let payload_590 = build_sync_v2_payload_from_parts(
        sync_id,
        "ik_pub_b64",
        "ek_pub_b64",
        "",
        "workstation-linux",
        Sync2RequestType::Conversation,
        SYNC2_PRIORITY_HIGH,
        0,
        &[Sync2QuerySpec {
            partition: String::new(),
            from: 0,
            to: SYNC2_MAX_TS_RANGE_END,
            limit: i64::from(i32::MAX),
        }],
    )
    .expect("valid 590 payload");
    let body_590 = build_sync_request_body(&payload_590, "req_1733200000000");
    let body_591 =
        build_sync_ack_delete_body(sync_id, SYNC_DISPOSE_SUCCESS, "req_ack_1733200000001");
    let body_592 = build_mobile_wakeup_body(sync_id, "req_wake_1733200000002");

    // (INV-5) WS 590 and 591 nest payload under `data`, whereas WS 592 uses a flat object.
    assert!(body_590.get("data").is_some());
    assert_eq!(body_590["reqId"], json!("req_1733200000000"));
    assert_eq!(
        body_590["data"]["req"]["batchSize"],
        json!(SYNC2_DEFAULT_BATCH_SIZE)
    );
    assert_eq!(body_591["data"]["syncId"], json!(sync_id));
    assert_eq!(body_591["data"]["reason"], json!(1));
    assert_eq!(body_591["data"]["toDevice"], json!(0));
    assert!(body_592.get("data").is_none());
    assert_eq!(body_592["syncId"], json!(sync_id));
    assert_eq!(body_592["toDevice"], json!(0));
    assert_eq!(body_592["reqId"], json!("req_wake_1733200000002"));

    // Wire header bytes match GV-057: 01 4e 02 00 (590), 01 4f 02 00 (591), 01 50 02 00 (592).
    let f590 = encode_frame(CMD_SYNC_REQUEST, 0, 1, Some(&body_590));
    let f591 = encode_frame(CMD_SYNC_ACK_DELETE, 0, 1, Some(&body_591));
    let f592 = encode_frame(CMD_SYNC_MOBILE_WAKE_UP, 0, 1, Some(&body_592));
    assert_eq!(&f590[0..4], &[0x01, 0x4E, 0x02, 0x00]);
    assert_eq!(&f591[0..4], &[0x01, 0x4F, 0x02, 0x00]);
    assert_eq!(&f592[0..4], &[0x01, 0x50, 0x02, 0x00]);
    assert_eq!(
        decode_frame(&f592).map(|(v, c, s, _)| (v, c, s)),
        Some((1, 592, 0))
    );

    // next_sync_req_id generates strictly unique IDs even in tight loops.
    let mut seen = HashSet::new();
    for _ in 0..64 {
        let id = next_sync_req_id(CMD_SYNC_REQUEST);
        assert!(id.starts_with("req_590_"));
        // (INV-5) Every generated reqId is unique.
        assert!(seen.insert(id));
    }

    // 12111 confirm_sync_msg body & "auth" domain candidates.
    let confirm_yes = build_confirm_sync_msg_body(sync_id, true, "test-imei-001");
    let confirm_no = build_confirm_sync_msg_body(sync_id, false, "test-imei-001");
    assert_eq!(
        confirm_yes,
        json!({"syncId": sync_id, "confirmed": 1, "imei": "test-imei-001"})
    );
    assert_eq!(
        confirm_no,
        json!({"syncId": sync_id, "confirmed": 0, "imei": "test-imei-001"})
    );
    let sess = Session::new(false, false, false).expect("offline Session::new");
    let auth_candidates = sess.candidates("auth");
    // (INV-5) cmd 12111 "auth" domain resolves to trusted Zalo auth hosts.
    assert!(!auth_candidates.is_empty());
    assert!(auth_candidates.iter().any(|h| h == AUTH));
    assert!(auth_candidates
        .iter()
        .all(|h| is_trusted_zalo_download_url(h)));

    // 16213 submit_sync_media_actions body & sync_action domain.
    let sync_list = json!([{"msgId": "9001", "type": "photo"}]);
    let media_body = build_sync_media_actions_body(&sync_list, "test-imei-001");
    assert_eq!(media_body["imei"], json!("test-imei-001"));
    assert_eq!(
        serde_json::from_str::<Value>(
            media_body["syncList"]
                .as_str()
                .expect("stringified syncList")
        )
        .expect("valid json"),
        sync_list
    );
    assert_eq!(service("sync_action"), Some(SYNC_ACTION));

    // 12054 /api/gid/decrypt (GV-064) & 12390 /api/znoise payload builders + response parsers.
    let gid_body =
        build_decrypt_global_noise_ids_body(&["SI3CK9AF63A7AJAI2BO5GLABA8IAQQ80".into()]);
    assert_eq!(
        gid_body,
        json!({"globalUids": "[\"SI3CK9AF63A7AJAI2BO5GLABA8IAQQ80\"]"})
    );
    let gid_map = parse_decrypt_global_noise_ids_response(&json!({
        "data": {
            "SI3CK9AF63A7AJAI2BO5GLABA8IAQQ80": "2227094117515267641",
            "ZERO_ENTRY": "0"
        }
    }));
    assert_eq!(
        gid_map
            .get("SI3CK9AF63A7AJAI2BO5GLABA8IAQQ80")
            .map(String::as_str),
        Some("2227094117515267641")
    );
    assert!(!gid_map.contains_key("ZERO_ENTRY"));

    let fids = vec!["100001".to_string()];
    let gids = vec!["900001".to_string()];
    let znoise_body = build_znoise_ids_body(&fids, &gids);
    assert_eq!(znoise_body, json!({"fids": ["100001"], "gids": ["900001"]}));
    let parsed_znoise = parse_znoise_response(
        &json!({
            "data": {
                "fids": {"100001": "NOISEDFRIEND00000000000000000001"},
                "gids": ["NOISEDGROUP000000000000000000002"]
            }
        }),
        &fids,
        &gids,
    );
    assert_eq!(
        parsed_znoise.resolve_to_local("NOISEDFRIEND00000000000000000001"),
        "100001"
    );
    assert_eq!(
        parsed_znoise.resolve_to_local("NOISEDGROUP000000000000000000002"),
        "900001"
    );

    // < 30 (cap 25) query batching enforcement.
    let make_queries = |n: usize| -> Vec<Sync2QuerySpec> {
        (0..n)
            .map(|i| Sync2QuerySpec {
                partition: format!("oneone/{i}"),
                from: 0,
                to: SYNC2_MAX_TS_RANGE_END,
                limit: 100,
            })
            .collect()
    };
    // (INV-5) Query count must be in 1..=25 (strictly < 30).
    assert!(build_sync_v2_payload_from_parts(
        sync_id,
        "ik",
        "ek",
        "",
        "dev",
        Sync2RequestType::Message,
        SYNC2_PRIORITY_NORMAL,
        1,
        &make_queries(0)
    )
    .is_err());
    assert!(build_sync_v2_payload_from_parts(
        sync_id,
        "ik",
        "ek",
        "",
        "dev",
        Sync2RequestType::Message,
        SYNC2_PRIORITY_NORMAL,
        1,
        &make_queries(SYNC2_MAX_QUERIES_PER_REQUEST)
    )
    .is_ok());
    assert!(build_sync_v2_payload_from_parts(
        sync_id,
        "ik",
        "ek",
        "",
        "dev",
        Sync2RequestType::Message,
        SYNC2_PRIORITY_NORMAL,
        1,
        &make_queries(SYNC2_MAX_QUERIES_PER_REQUEST + 1)
    )
    .is_err());
    assert!(build_sync_v2_payload_from_parts(
        sync_id,
        "ik",
        "ek",
        "",
        "dev",
        Sync2RequestType::Message,
        SYNC2_PRIORITY_NORMAL,
        1,
        &make_queries(30)
    )
    .is_err());
}

#[test]
fn extract_sync_control_events_v2_parses_active_idle_cancel_and_batch_idx() {
    let payload = json!({
        "controls": [
            {
                "content": {
                    "act_type": "transfer_sync2",
                    "act": "transfer_status",
                    "data": json!({"syncId": "s-1", "status": 1}).to_string()
                }
            },
            {
                "content": {
                    "act_type": "transfer_sync2",
                    "act": "transfer_status",
                    "data": {"syncId": "s-1", "status": 2}
                }
            },
            {
                "content": {
                    "act_type": "transfer_sync2",
                    "act": "transfer_status",
                    "data": {"syncId": "s-1", "status": 7}
                }
            },
            {
                "content": {
                    "act_type": "transfer_sync2",
                    "act": "upload_batch",
                    "data": {
                        "syncId": "s-1",
                        "msgUrl": "https://f1.zdn.vn/sync/batch0",
                        "batchType": 2,
                        "idx": 0,
                        "isLast": 0,
                        "err": 0
                    }
                }
            },
            {
                "content": {
                    "act_type": "transfer_sync2",
                    "act": "upload_batch",
                    "data": {
                        "syncId": "s-1",
                        "msgUrl": "",
                        "batchType": 1,
                        "idx": 1,
                        "isLast": 1,
                        "err": 0
                    }
                }
            }
        ]
    });

    let events = extract_sync_control_events_v2(&payload);
    // (INV-5) Typed parser preserves SyncV2MobileActive, SyncV2MobileIdle, UserCancelled, and SyncV2Batch.idx.
    assert_eq!(
        events,
        vec![
            SyncControlEventV2::SyncV2MobileActive {
                sync_id: "s-1".to_string()
            },
            SyncControlEventV2::SyncV2MobileIdle {
                sync_id: "s-1".to_string()
            },
            SyncControlEventV2::UserCancelled {
                sync_id: Some("s-1".to_string())
            },
            SyncControlEventV2::SyncV2Batch {
                url: "https://f1.zdn.vn/sync/batch0".to_string(),
                sync_id: "s-1".to_string(),
                batch_type: 2,
                idx: Some(0),
                is_last: false
            },
            SyncControlEventV2::SyncV2EmptyDone {
                sync_id: "s-1".to_string(),
                idx: Some(1)
            }
        ]
    );
}

#[test]
fn url_allowlist_enforces_trusted_https_zalo_domains() {
    let accepted = [
        "https://f1.zdn.vn/sync/batch.bin",
        "https://zdn.vn/sync",
        "https://chat.zalo.me/api/file",
        "https://zalo.me/x",
        "https://cdn.zadn.vn/backup.tar",
        "https://wpa.zaloapp.com/download",
        "https://f1.zdn.vn:443/sync/batch",
    ];
    for url in accepted {
        // (INV-6) Trusted HTTPS Zalo domains on port 443 are accepted.
        assert!(
            is_trusted_zalo_download_url(url),
            "expected accepted: {url}"
        );
        assert!(
            is_trusted_zalo_cookie_host(url),
            "expected cookie host accepted: {url}"
        );
    }

    let rejected = [
        "http://f1.zdn.vn/sync/batch.bin",
        "https://evil.com/sync/batch.bin",
        "https://evil-zdn.vn/sync/batch.bin",
        "https://zdn.vn.evil.com/sync/batch.bin",
        "https://127.0.0.1/sync/batch.bin",
        "https://[::1]/sync/batch.bin",
        "https://user@zdn.vn/sync/batch.bin",
        "https://user:pass@f1.zdn.vn/sync/batch.bin",
        "https://f1.zdn.vn:8443/sync/batch.bin",
        "https://f1.zdn.vn:80/sync/batch.bin",
        "ftp://f1.zdn.vn/sync/batch.bin",
        "",
        "https://f1.zdn.vn/\nnewline",
    ];
    let sess = Session::new(false, false, false).expect("offline Session::new");
    for url in rejected {
        // (INV-6) Plain HTTP, untrusted domains, IP literals, userinfo, and non-443 ports are rejected.
        assert!(
            !is_trusted_zalo_download_url(url),
            "expected rejected: {url}"
        );
        assert!(
            sess.build_trusted_download_request(url, Duration::from_secs(5))
                .is_err(),
            "Session::build_trusted_download_request must reject {url}"
        );
    }
}

#[test]
fn idle_active_timer_enforces_10s_resume_floor_deterministically() {
    // (INV-7) compute_resumed_batch_wait_ms matches Zalo PC 10_000 ms floor math.
    assert_eq!(compute_resumed_batch_wait_ms(30_000, 0), 30_000);
    assert_eq!(compute_resumed_batch_wait_ms(30_000, 5_000), 25_000);
    assert_eq!(compute_resumed_batch_wait_ms(30_000, 20_000), 10_000);
    assert_eq!(
        compute_resumed_batch_wait_ms(30_000, 25_000),
        SYNC_IDLE_RESUME_FLOOR_MS
    );
    assert_eq!(
        compute_resumed_batch_wait_ms(30_000, 30_000),
        SYNC_IDLE_RESUME_FLOOR_MS
    );
    assert_eq!(compute_resumed_batch_wait_ms(30_000, 35_000), 5_000);
    assert_eq!(compute_resumed_batch_wait_ms(30_000, 40_000), 0);
    assert_eq!(compute_resumed_batch_wait_ms(5_000, 3_000), 5_000);

    let t0 = Instant::now();
    let mut timer = BatchWaitTimer::new(SYNC_BATCH_TIMEOUT_MS, true);
    timer.start_at(BatchWaitKind::Batch, SYNC_BATCH_TIMEOUT_MS, t0);
    // Spend 25 s active, then mobile goes Idle for 2 minutes.
    assert!(timer.pause_at(t0 + Duration::from_secs(25)));
    assert!(timer.is_paused());
    assert_eq!(timer.spent_ms(), 25_000);
    assert_eq!(timer.expired_kind_at(t0 + Duration::from_secs(145)), None);

    // Mobile returns Active: resumed timer must grant the 10_000 ms floor.
    let resumed_ms = timer
        .resume_at(t0 + Duration::from_secs(145))
        .expect("resumes from idle");
    // (INV-7) Resumed batch wait timer respects 10_000 ms floor and expires only after it elapses.
    assert_eq!(resumed_ms, SYNC_IDLE_RESUME_FLOOR_MS);
    assert!(!timer.is_paused());
    assert!(timer.is_resumed());
    assert_eq!(timer.expired_kind_at(t0 + Duration::from_secs(154)), None);
    assert_eq!(
        timer.expired_kind_at(t0 + Duration::from_secs(155)),
        Some(BatchWaitKind::Batch)
    );
}

#[test]
fn state_machine_orders_out_of_order_batches_handles_v1_fallback_and_registry_resets() {
    let t0 = Instant::now();
    let kp = SyncCurveKeyPair::from_private_bytes([0x11_u8; 32]);
    let mut state =
        SyncV2SessionState::new("sync-ooo".to_string(), kp, SyncSessionOptions::default());
    state.mark_requested_at(t0);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::UserConfirmed {
            sync_id: Some("sync-ooo".to_string()),
            bypass: false
        },
        t0 + Duration::from_millis(100),
    ));

    // Out-of-order: batchType=1 (idx=2 is_last, then idx=1) arrives BEFORE batchType=2 (idx=0).
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://f1.zdn.vn/b2".to_string(),
            sync_id: "sync-ooo".to_string(),
            batch_type: BATCH_TYPE_MESSAGE,
            idx: Some(2),
            is_last: true,
        },
        t0 + Duration::from_millis(200),
    ));
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://f1.zdn.vn/b1".to_string(),
            sync_id: "sync-ooo".to_string(),
            batch_type: BATCH_TYPE_MESSAGE,
            idx: Some(1),
            is_last: false,
        },
        t0 + Duration::from_millis(300),
    ));
    assert_eq!(state.step(), &SyncSessionStep::ReceivingBackup);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://f1.zdn.vn/b0".to_string(),
            sync_id: "sync-ooo".to_string(),
            batch_type: BATCH_TYPE_METADATA_EMBEDDED,
            idx: Some(0),
            is_last: false,
        },
        t0 + Duration::from_millis(400),
    ));
    // (INV-7) Session is fulfilled once 0..total_batches are received and drains batchType=2 first.
    assert_eq!(state.step(), &SyncSessionStep::Fulfilled);
    let drained = state.drain_ready_batches();
    assert_eq!(drained.len(), 3);
    assert_eq!(drained[0].batch_type, BATCH_TYPE_METADATA_EMBEDDED);
    assert_eq!(drained[0].idx, 0);
    assert_eq!(drained[1].idx, 1);
    assert_eq!(drained[2].idx, 2);

    // 211 / 1034 immediate V1 fallback detection across state machine and WS ACK helpers.
    for fallback_code in [SYNC_V2_FALLBACK_ERR_211, SYNC_V2_FALLBACK_ERR_1034] {
        let mut fb_state = SyncV2SessionState::new(
            format!("sync-fb-{fallback_code}"),
            SyncCurveKeyPair::from_private_bytes([0x22_u8; 32]),
            SyncSessionOptions::default(),
        );
        fb_state.mark_requested_at(t0);
        assert!(fb_state.apply_control_event_at(
            &SyncControlEventV2::SyncV2Error {
                sync_id: format!("sync-fb-{fallback_code}"),
                idx: None,
                err: i64::from(fallback_code),
                message: "fallback".to_string(),
                is_last: true,
            },
            t0 + Duration::from_millis(50),
        ));
        // (INV-7) Error codes 211 and 1034 transition immediately to FallbackV1.
        assert_eq!(fb_state.step(), &SyncSessionStep::FallbackV1);
        assert_eq!(
            fb_state.failure_reason(),
            Some(&SyncFailureReason::ProtocolError(fallback_code))
        );

        let ack = WsSyncAck {
            cmd: CMD_SYNC_REQUEST,
            req_id: "r1".to_string(),
            error_code: i64::from(fallback_code),
            error_message: String::new(),
            data: Value::Null,
        };
        assert!(!ack.is_ok());
        assert!(ack.is_v1_fallback_error());
        let ack_err = WsSyncAckError::ServerError {
            cmd: CMD_SYNC_REQUEST,
            error_code: i64::from(fallback_code),
            error_message: String::new(),
        };
        assert!(ack_err.is_v1_fallback_error());
    }

    // Registry fail_all_on_socket_closed and reset_for_account_switch.
    let registry = SyncSessionRegistry::new();
    let rx_active = registry.register_session(
        "sync-active".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x33_u8; 32]),
        SyncSessionOptions::default(),
    );
    let _rx_done = registry.register_session(
        "sync-done".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x44_u8; 32]),
        SyncSessionOptions::default(),
    );
    registry.apply_control_event_at(
        &SyncControlEventV2::UserConfirmed {
            sync_id: Some("sync-done".to_string()),
            bypass: false,
        },
        t0,
    );
    registry.apply_control_event_at(
        &SyncControlEventV2::SyncV2EmptyDone {
            sync_id: "sync-done".to_string(),
            idx: Some(0),
        },
        t0,
    );
    assert!(registry.any_confirmed_in_user_session());

    registry.fail_all_on_socket_closed();
    // (INV-7) fail_all_on_socket_closed fails active sessions with SocketClosed without clobbering Fulfilled ones.
    assert_eq!(
        rx_active.borrow().step,
        SyncSessionStep::Failed(SyncFailureReason::SocketClosed)
    );
    assert_eq!(
        registry.snapshot("sync-done").expect("done snapshot").step,
        SyncSessionStep::Fulfilled
    );

    // WS ACK waiter cancellation on socket close & resolution on payload.
    let mut rx_waiter_ok = register_sync_ack_waiter("req_590_test_ok");
    assert!(complete_sync_ack_from_payload(
        CMD_SYNC_REQUEST,
        &json!({"reqId": "req_590_test_ok", "error_code": 0, "data": {}})
    ));
    let resolved = rx_waiter_ok
        .try_recv()
        .expect("ACK delivered")
        .expect("ok ACK");
    assert!(resolved.is_ok());

    // Nested /data/error_code=211 inside top-level error_code=0 resolves as ServerError(211).
    let mut rx_nested = register_sync_ack_waiter("req_590_nested_211");
    assert!(complete_sync_ack_from_payload(
        CMD_SYNC_REQUEST,
        &json!({
            "error_code": 0,
            "data": "{\"data\":{\"reqId\":\"req_590_nested_211\",\"error_code\":211}}"
        })
    ));
    let nested_err = rx_nested
        .try_recv()
        .expect("ACK delivered")
        .expect_err("must fail with 211");
    assert!(matches!(
        nested_err,
        WsSyncAckError::ServerError {
            error_code: 211,
            ..
        }
    ));
    assert!(nested_err.is_v1_fallback_error());

    let mut rx_waiter_closed = register_sync_ack_waiter("req_590_test_close");
    assert!(clear_pending_sync_ack_waiters() >= 1);
    let closed_err = rx_waiter_closed
        .try_recv()
        .expect("closed error delivered")
        .expect_err("must be SocketClosed");
    assert_eq!(closed_err, WsSyncAckError::SocketClosed);

    // reset_for_account_switch clears all sessions, resets confirmation state, and marks watchers Released.
    let rx_switch = registry.register_session(
        "sync-switch".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x55_u8; 32]),
        SyncSessionOptions::default(),
    );
    registry.reset_for_account_switch();
    // (INV-7) Account switch releases all active sessions and resets user-session confirmation tracking.
    assert_eq!(registry.session_count(), 0);
    assert_eq!(registry.active_sync_id(), None);
    assert!(!registry.any_confirmed_in_user_session());
    assert_eq!(rx_switch.borrow().step, SyncSessionStep::Released);
}

#[test]
fn sync_v2_early_last_idx_502_keeps_session_open_for_trailing_batches() {
    let t0 = Instant::now();
    let mut state = SyncV2SessionState::new(
        "sync-early-502-last".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x66_u8; 32]),
        SyncSessionOptions::default(),
    );
    state.mark_requested_at(t0);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::UserConfirmed {
            sync_id: Some("sync-early-502-last".to_string()),
            bypass: true,
        },
        t0 + Duration::from_millis(100),
    ));

    // Mobile emits per-partition 502 errors including idx=25 (isLast=true) before real batches upload.
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Error {
            sync_id: "sync-early-502-last".to_string(),
            idx: Some(17),
            err: 502,
            message: "err".to_string(),
            is_last: false,
        },
        t0 + Duration::from_millis(200),
    ));
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Error {
            sync_id: "sync-early-502-last".to_string(),
            idx: Some(25),
            err: 502,
            message: "err".to_string(),
            is_last: true,
        },
        t0 + Duration::from_millis(210),
    ));
    assert_eq!(state.step(), &SyncSessionStep::ReceivingBackup);

    // 4 seconds later (before 8s error-only grace), real metadata + message batches arrive.
    assert_eq!(state.check_timeout_at(t0 + Duration::from_millis(4_210)), None);
    assert_eq!(state.step(), &SyncSessionStep::ReceivingBackup);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://files-wpa.chat.zalo.me/meta".to_string(),
            sync_id: "sync-early-502-last".to_string(),
            batch_type: BATCH_TYPE_METADATA_EMBEDDED,
            idx: Some(0),
            is_last: false,
        },
        t0 + Duration::from_millis(4_300),
    ));
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://files-wpa.chat.zalo.me/b4".to_string(),
            sync_id: "sync-early-502-last".to_string(),
            batch_type: 1,
            idx: Some(4),
            is_last: false,
        },
        t0 + Duration::from_millis(4_500),
    ));
    assert_eq!(state.step(), &SyncSessionStep::ReceivingBackup);

    // 3 seconds of quiet after real data batches completes cleanly as Fulfilled.
    assert_eq!(state.check_timeout_at(t0 + Duration::from_millis(7_600)), None);
    assert_eq!(state.step(), &SyncSessionStep::Fulfilled);
}

#[test]
fn sync_v2_missing_is_last_after_metadata_fulfills_after_quiet_window() {
    let t0 = Instant::now();
    let mut state = SyncV2SessionState::new(
        "sync-no-is-last".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x77_u8; 32]),
        SyncSessionOptions::default(),
    );
    state.mark_requested_at(t0);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::UserConfirmed {
            sync_id: Some("sync-no-is-last".to_string()),
            bypass: true,
        },
        t0 + Duration::from_millis(50),
    ));
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://files-wpa.chat.zalo.me/meta".to_string(),
            sync_id: "sync-no-is-last".to_string(),
            batch_type: BATCH_TYPE_METADATA_EMBEDDED,
            idx: Some(0),
            is_last: false,
        },
        t0 + Duration::from_millis(100),
    ));
    state.set_session_record(zalo_rust::sync_v2_crypto::Sync2SessionRecord {
        session_id: [1_u8; 32],
        session_key: [2_u8; 32],
        session_aad: 42,
    });
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://files-wpa.chat.zalo.me/b1".to_string(),
            sync_id: "sync-no-is-last".to_string(),
            batch_type: 1,
            idx: Some(1),
            is_last: false,
        },
        t0 + Duration::from_millis(200),
    ));
    // Still ReceivingBackup before 6s quiet window elapses.
    assert_eq!(state.check_timeout_at(t0 + Duration::from_millis(5_000)), None);
    assert_eq!(state.step(), &SyncSessionStep::ReceivingBackup);
    // Once 6s quiet window passes without isLast, completes cleanly as Fulfilled (no 30s timeout).
    assert_eq!(state.check_timeout_at(t0 + Duration::from_millis(6_300)), None);
    assert_eq!(state.step(), &SyncSessionStep::Fulfilled);
}

#[test]
fn sync_v2_error_only_grace_expiry_and_nested_ack_errors() {
    let t0 = Instant::now();
    let mut state = SyncV2SessionState::new(
        "sync-err-only".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x88_u8; 32]),
        SyncSessionOptions::default(),
    );
    state.mark_requested_at(t0);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::SyncV2Error {
            sync_id: "sync-err-only".to_string(),
            idx: Some(0),
            err: 502,
            message: "err".to_string(),
            is_last: true,
        },
        t0 + Duration::from_millis(100),
    ));
    assert_eq!(state.step(), &SyncSessionStep::ReceivingBackup);
    // After 8s error-only grace with no usable data, fails with ProtocolError(502).
    assert_eq!(
        state.check_timeout_at(t0 + Duration::from_millis(8_200)),
        Some(SyncFailureReason::ProtocolError(502))
    );
    assert_eq!(
        state.step(),
        &SyncSessionStep::Failed(SyncFailureReason::ProtocolError(502))
    );

    // Unindexed duplicate URL with isLast=true updates total_batches and fulfills.
    let mut unidx = SyncV2SessionState::new(
        "sync-unidx".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x89_u8; 32]),
        SyncSessionOptions::default(),
    );
    unidx.mark_requested_at(t0);
    assert!(unidx.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://files-wpa.chat.zalo.me/meta-only".to_string(),
            sync_id: "sync-unidx".to_string(),
            batch_type: BATCH_TYPE_METADATA_EMBEDDED,
            idx: None,
            is_last: false,
        },
        t0 + Duration::from_millis(50),
    ));
    assert_eq!(unidx.step(), &SyncSessionStep::ReceivingBackup);
    assert!(unidx.apply_control_event_at(
        &SyncControlEventV2::SyncV2Batch {
            url: "https://files-wpa.chat.zalo.me/meta-only".to_string(),
            sync_id: "sync-unidx".to_string(),
            batch_type: BATCH_TYPE_METADATA_EMBEDDED,
            idx: None,
            is_last: true,
        },
        t0 + Duration::from_millis(80),
    ));
    assert_eq!(unidx.step(), &SyncSessionStep::Fulfilled);
    unidx.record_batch_import_failure(SyncFailureReason::CryptoError);
    assert_eq!(
        unidx.step(),
        &SyncSessionStep::Failed(SyncFailureReason::CryptoError)
    );
}

#[test]
fn v1_user_confirm_rejection_stays_none_while_v2_transfer_status_is_always_some() {
    use serde_json::json;
    use zalo_rust::chat::{extract_sync_control_events_v2, SyncControlEventV2};

    let v1_reject_payload = json!({
        "controls": [{
            "content": {
                "act_type": "transfer_msg",
                "act": "user_confirm",
                "data": "{\"user_action\":0}"
            }
        }]
    });
    let v1_events = extract_sync_control_events_v2(&v1_reject_payload);
    assert_eq!(
        v1_events,
        vec![SyncControlEventV2::UserRejected { sync_id: None }],
        "V1 user_confirm rejection must emit sync_id: None so V1 wait terminates"
    );

    let v2_reject_without_sid = json!({
        "controls": [{
            "content": {
                "act_type": "transfer_sync2",
                "act": "transfer_status",
                "data": "{\"status\":6}"
            }
        }]
    });
    let v2_events = extract_sync_control_events_v2(&v2_reject_without_sid);
    assert_eq!(
        v2_events,
        vec![SyncControlEventV2::UserRejected {
            sync_id: Some(String::new())
        }],
        "V2 transfer_status rejection must always emit Some(_) even when syncId is omitted"
    );
}

#[test]
fn sync_v2_session_state_routes_empty_sync_id_rejection_and_ignores_mismatch() {
    use zalo_rust::chat::SyncControlEventV2;

    let t0 = Instant::now();
    let mut state = SyncV2SessionState::new(
        "sync-active-v2".to_string(),
        SyncCurveKeyPair::from_private_bytes([0x90_u8; 32]),
        SyncSessionOptions::default(),
    );
    state.mark_requested_at(t0);
    assert!(!state.apply_control_event_at(
        &SyncControlEventV2::UserRejected {
            sync_id: Some("sync-other".to_string()),
        },
        t0 + Duration::from_millis(20),
    ));
    assert_eq!(state.step(), &SyncSessionStep::Requested);
    assert!(state.apply_control_event_at(
        &SyncControlEventV2::UserRejected {
            sync_id: Some(String::new()),
        },
        t0 + Duration::from_millis(40),
    ));
    assert_eq!(state.step(), &SyncSessionStep::Rejected);
}
