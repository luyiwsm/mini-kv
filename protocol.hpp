#pragma once

#include <arpa/inet.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace minikv {

// 12 字节定长包头布局（网络大端序）：
// [0..1]  Magic   (uint16_t) = 0x4B56 ('K', 'V')
// [2]     Op      (uint8_t)  = 1(SET), 2(GET), 3(DEL)
// [3]     Status  (uint8_t)  = 0(OK), 1(NOT_FOUND), 2(BAD_REQUEST)
// [4..7]  KeyLen  (uint32_t)
// [8..11] ValLen  (uint32_t)
// [12..]  Key (KeyLen bytes) + Value (ValLen bytes)

constexpr uint16_t kMagic = 0x4B56;
constexpr size_t kHeaderSize = 12;
constexpr uint32_t kMaxKeyLen = 1024;        // 1 KB
constexpr uint32_t kMaxValLen = 1024 * 1024; // 1 MB

enum class Op : uint8_t {
    kSet = 1,
    kGet = 2,
    kDel = 3,
};

enum class Status : uint8_t {
    kOk = 0,
    kNotFound = 1,
    kBadRequest = 2,
};

enum class ParseResult {
    kOk,         // 拆出 1 条完整帧，且已从 in_buf 头部移除该帧字节
    kIncomplete, // 半包：字节不足，in_buf 保持不变
    kError,      // 协议非法，调用方应断开连接
};

struct Frame {
    Op op = Op::kGet;
    Status status = Status::kOk;
    std::string key;
    std::string value;
};

/*
 * TODO 1: 编码一帧为二进制字节流
 * 要求：
 *   1. 将 kMagic、op、status、key.size()、value.size() 按大端序写入 12 字节包头
 *      （提示：htons / htonl + std::memcpy，不要强转结构体指针）
 *   2. 后面依次拼接 frame.key 和 frame.value 的原始字节
 */
inline std::string encode_frame(const Frame& frame) {
    char hdr[kHeaderSize];
    uint16_t net_magic = htons(kMagic);
    std::memcpy(hdr + 0, &net_magic, 2);
    hdr[2] = static_cast<char>(frame.op);
    hdr[3] = static_cast<char>(frame.status);

    uint32_t net_klen = htonl(static_cast<uint32_t>(frame.key.size()));
    std::memcpy(hdr + 4, &net_klen, 4);

    uint32_t net_vlen = htonl(static_cast<uint32_t>(frame.value.size()));
    std::memcpy(hdr + 8, &net_vlen, 4);

    std::string out;
    out.reserve(kHeaderSize + frame.key.size() + frame.value.size());
    out.append(hdr, kHeaderSize);
    out.append(frame.key);
    out.append(frame.value);
    return out;
}

/*
 * TODO 2: 从流式接收缓冲区 in_buf 尝试拆出 1 条完整帧
 * 要求：
 *   1. 若 in_buf.size() < kHeaderSize，返回 kIncomplete
 *   2. 用 std::memcpy + ntohs / ntohl 读取包头 5 个字段
 *   3. 校验合法性（任一失败返回 kError）：
 *      - magic 必须等于 kMagic
 *      - raw_op 必须是 1(kSet) / 2(kGet) / 3(kDel)
 *      - raw_status 必须是 0(kOk) / 1(kNotFound) / 2(kBadRequest)
 *      - key_len <= kMaxKeyLen 且 val_len <= kMaxValLen
 *      - 若 is_request == true：
 *          * key_len 必须 > 0
 *          * 若 op 为 kGet 或 kDel，则 val_len 必须 == 0
 *   4. 用 size_t 计算 total_len = kHeaderSize + key_len + val_len（防溢出）：
 *      - 若 in_buf.size() < total_len，返回 kIncomplete（不动 in_buf）
 *   5. 切出 key 和 value 填入 out_frame，调用 in_buf.erase(0, total_len)，返回 kOk
 */
inline ParseResult try_parse_frame(std::string& in_buf, Frame& out_frame,
                                   bool is_request = true) {
    if(in_buf.size() < kHeaderSize)return ParseResult::kIncomplete;
    const char *p = in_buf.data();

    uint16_t net_magic = 0;
    std::memcpy(&net_magic, p+0, 2);
    uint16_t magic = ntohs(net_magic);

    uint8_t raw_op = static_cast<uint8_t>(p[2]);
    uint8_t raw_status = static_cast<uint8_t>(p[3]);

    uint32_t net_klen = 0;
    std::memcpy(&net_klen, p + 4, 4);
    uint32_t key_len = ntohl(net_klen);

    uint32_t net_vlen = 0;
    std::memcpy(&net_vlen, p + 8, 4);
    uint32_t val_len = ntohl(net_vlen);

        // 第 3 步：包头合法性校验
    if (magic != kMagic) {
        return ParseResult::kError;
    }
    if (raw_op < 1 || raw_op > 3) {       // 1(kSet) / 2(kGet) / 3(kDel)
        return ParseResult::kError;
    }
    if (raw_status > 2) {                 // uint8_t >= 0，只能是 0 / 1 / 2
        return ParseResult::kError;
    }
    if (key_len > kMaxKeyLen || val_len > kMaxValLen) {
        return ParseResult::kError;
    }

    Op op = static_cast<Op>(raw_op);
    Status status = static_cast<Status>(raw_status);

    if (is_request) {
        // TODO: 补上两行请求专属校验：
        // 1. key_len == 0 时返回 ParseResult::kError
        // 2. (op == Op::kGet || op == Op::kDel) && val_len != 0 时返回 ParseResult::kError
        if(key_len == 0)return ParseResult::kError;
        if((op == Op::kGet || op == Op::kDel) && val_len != 0)return ParseResult::kError;
    }

    // 第 4 步：用 size_t 算总长（防溢出），字节不够就返回半包且不动 in_buf
    size_t total_len = kHeaderSize + static_cast<size_t>(key_len) + static_cast<size_t>(val_len);
    if (in_buf.size() < total_len) {
        return ParseResult::kIncomplete;
    }

    // 第 5 步：切出 key 和 value，消费掉 in_buf 头部这一帧
    out_frame.op = op;
    out_frame.status = status;
    out_frame.key = in_buf.substr(kHeaderSize, key_len);
    out_frame.value = in_buf.substr(kHeaderSize + key_len, val_len);
    in_buf.erase(0, total_len);
    return ParseResult::kOk;
}

} // namespace minikv
