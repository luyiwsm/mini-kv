#include "protocol.hpp"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>

using namespace minikv;

static std::string make_raw_header(uint16_t magic, uint8_t op, uint8_t status,
                                   uint32_t klen, uint32_t vlen) {
    char hdr[kHeaderSize];
    uint16_t nm = htons(magic);
    uint32_t nk = htonl(klen);
    uint32_t nv = htonl(vlen);
    std::memcpy(hdr + 0, &nm, 2);
    hdr[2] = static_cast<char>(op);
    hdr[3] = static_cast<char>(status);
    std::memcpy(hdr + 4, &nk, 4);
    std::memcpy(hdr + 8, &nv, 4);
    return std::string(hdr, kHeaderSize);
}

static void test_roundtrip_and_big_endian() {
    Frame req{Op::kSet, Status::kOk, "name", "alice"};
    std::string raw = encode_frame(req);
    assert(raw.size() == kHeaderSize + 4 + 5);

    // 逐字节检查网络大端序：0x4B 0x56 | 0x01 | 0x00 | 00 00 00 04 | 00 00 00 05
    auto byte_at = [&](size_t idx) { return static_cast<uint8_t>(raw[idx]); };
    assert(byte_at(0) == 0x4B);
    assert(byte_at(1) == 0x56);
    assert(byte_at(2) == 1);
    assert(byte_at(3) == 0);
    assert(byte_at(4) == 0 && byte_at(5) == 0 && byte_at(6) == 0 && byte_at(7) == 4);
    assert(byte_at(8) == 0 && byte_at(9) == 0 && byte_at(10) == 0 && byte_at(11) == 5);

    Frame out;
    assert(try_parse_frame(raw, out, true) == ParseResult::kOk);
    assert(raw.empty());
    assert(out.op == Op::kSet);
    assert(out.status == Status::kOk);
    assert(out.key == "name");
    assert(out.value == "alice");

    // GET / DEL 往返
    Frame get_req{Op::kGet, Status::kOk, "k1", ""};
    std::string g_raw = encode_frame(get_req);
    Frame g_out;
    assert(try_parse_frame(g_raw, g_out, true) == ParseResult::kOk);
    assert(g_out.op == Op::kGet && g_out.key == "k1" && g_out.value.empty());

    std::cout << "[PASS] 1. roundtrip_and_big_endian\n";
}

static void test_binary_safe_null_bytes() {
    std::string bin_key("k\0a\0", 4);
    std::string bin_val("\0v\x01\xff\0end", 8);
    Frame req{Op::kSet, Status::kOk, bin_key, bin_val};

    std::string raw = encode_frame(req);
    Frame out;
    assert(try_parse_frame(raw, out, true) == ParseResult::kOk);
    assert(raw.empty());
    assert(out.key == bin_key);
    assert(out.value == bin_val);

    std::cout << "[PASS] 2. binary_safe_null_bytes\n";
}

static void test_response_empty_key() {
    Frame resp1{Op::kGet, Status::kNotFound, "", ""};
    std::string raw1 = encode_frame(resp1);
    Frame out1;
    assert(try_parse_frame(raw1, out1, false) == ParseResult::kOk);
    assert(out1.op == Op::kGet && out1.status == Status::kNotFound);
    assert(out1.key.empty() && out1.value.empty());

    Frame resp2{Op::kGet, Status::kOk, "", "found_val"};
    std::string raw2 = encode_frame(resp2);
    Frame out2;
    assert(try_parse_frame(raw2, out2, false) == ParseResult::kOk);
    assert(out2.status == Status::kOk && out2.value == "found_val");

    std::cout << "[PASS] 3. response_empty_key\n";
}

static void test_half_packet_byte_by_byte() {
    Frame req{Op::kSet, Status::kOk, "hello", "world_12345"};
    std::string full = encode_frame(req);

    std::string in_buf;
    Frame out;
    for (size_t i = 0; i + 1 < full.size(); ++i) {
        in_buf.push_back(full[i]);
        assert(try_parse_frame(in_buf, out, true) == ParseResult::kIncomplete);
        assert(in_buf.size() == i + 1); // 半包期间绝不能破坏 in_buf
    }

    in_buf.push_back(full.back());
    assert(try_parse_frame(in_buf, out, true) == ParseResult::kOk);
    assert(in_buf.empty());
    assert(out.op == Op::kSet && out.key == "hello" && out.value == "world_12345");

    std::cout << "[PASS] 4. half_packet_byte_by_byte\n";
}

static void test_sticky_pipeline() {
    std::string in_buf;
    in_buf += encode_frame(Frame{Op::kSet, Status::kOk, "a", "1"});
    in_buf += encode_frame(Frame{Op::kGet, Status::kOk, "a", ""});
    in_buf += encode_frame(Frame{Op::kDel, Status::kOk, "a", ""});

    Frame f1, f2, f3, f4;
    assert(try_parse_frame(in_buf, f1, true) == ParseResult::kOk);
    assert(f1.op == Op::kSet && f1.key == "a" && f1.value == "1");

    assert(try_parse_frame(in_buf, f2, true) == ParseResult::kOk);
    assert(f2.op == Op::kGet && f2.key == "a" && f2.value.empty());

    assert(try_parse_frame(in_buf, f3, true) == ParseResult::kOk);
    assert(f3.op == Op::kDel && f3.key == "a" && f3.value.empty());

    assert(try_parse_frame(in_buf, f4, true) == ParseResult::kIncomplete);
    assert(in_buf.empty());

    std::cout << "[PASS] 5. sticky_pipeline\n";
}

static void test_mixed_sticky_and_half() {
    std::string p1 = encode_frame(Frame{Op::kSet, Status::kOk, "k1", "v1"});
    std::string p2 = encode_frame(Frame{Op::kSet, Status::kOk, "k2", "v2_long"});

    // 先喂第 1 帧全部 + 第 2 帧前 14 字节
    std::string in_buf = p1 + p2.substr(0, 14);
    Frame out;
    assert(try_parse_frame(in_buf, out, true) == ParseResult::kOk);
    assert(out.key == "k1" && out.value == "v1");
    assert(in_buf.size() == 14);

    assert(try_parse_frame(in_buf, out, true) == ParseResult::kIncomplete);
    assert(in_buf.size() == 14);

    // 补齐第 2 帧剩余部分
    in_buf += p2.substr(14);
    assert(try_parse_frame(in_buf, out, true) == ParseResult::kOk);
    assert(out.key == "k2" && out.value == "v2_long");
    assert(in_buf.empty());

    std::cout << "[PASS] 6. mixed_sticky_and_half\n";
}

static void test_invalid_magic_op_and_request_rules() {
    Frame out;

    // 1. 非法 Magic
    std::string bad_magic = make_raw_header(0x1234, 1, 0, 1, 1) + "ab";
    assert(try_parse_frame(bad_magic, out, true) == ParseResult::kError);

    // 2. 非法 Op
    std::string bad_op = make_raw_header(kMagic, 99, 0, 1, 0) + "a";
    assert(try_parse_frame(bad_op, out, true) == ParseResult::kError);

    // 3. 非法 Status
    std::string bad_status = make_raw_header(kMagic, 1, 9, 1, 0) + "a";
    assert(try_parse_frame(bad_status, out, true) == ParseResult::kError);

    // 4. 请求空 Key
    std::string empty_key = make_raw_header(kMagic, 1, 0, 0, 3) + "abc";
    assert(try_parse_frame(empty_key, out, true) == ParseResult::kError);

    // 5. GET 带非零 ValLen
    std::string get_with_val = make_raw_header(kMagic, 2, 0, 1, 2) + "abc";
    assert(try_parse_frame(get_with_val, out, true) == ParseResult::kError);

    // 6. DEL 带非零 ValLen
    std::string del_with_val = make_raw_header(kMagic, 3, 0, 1, 1) + "ab";
    assert(try_parse_frame(del_with_val, out, true) == ParseResult::kError);

    std::cout << "[PASS] 7. invalid_magic_op_and_request_rules\n";
}

static void test_oversize_and_overflow_attack() {
    Frame out;

    // 仅 12 字节包头，伪造 ValLen = 0xFFFFFFFF（防 uint32_t 溢出回绕）
    std::string overflow_hdr = make_raw_header(kMagic, 1, 0, 1, 0xFFFFFFFFu);
    assert(try_parse_frame(overflow_hdr, out, true) == ParseResult::kError);

    // KeyLen 超过 kMaxKeyLen
    std::string big_key_hdr = make_raw_header(kMagic, 1, 0, kMaxKeyLen + 1, 0);
    assert(try_parse_frame(big_key_hdr, out, true) == ParseResult::kError);

    // ValLen 超过 kMaxValLen
    std::string big_val_hdr = make_raw_header(kMagic, 1, 0, 1, kMaxValLen + 1);
    assert(try_parse_frame(big_val_hdr, out, true) == ParseResult::kError);

    std::cout << "[PASS] 8. oversize_and_overflow_attack\n";
}

int main() {
    test_roundtrip_and_big_endian();
    test_binary_safe_null_bytes();
    test_response_empty_key();
    test_half_packet_byte_by_byte();
    test_sticky_pipeline();
    test_mixed_sticky_and_half();
    test_invalid_magic_op_and_request_rules();
    test_oversize_and_overflow_attack();
    std::cout << "ALL 8 PROTOCOL TESTS PASSED!\n";
    return 0;
}
