#include "lru_cache.hpp"

#include <cassert>
#include <iostream>
#include <string>

using minikv::LruCache;

int main() {
    // 1. 基本 SET / GET 与未命中
    {
        LruCache cache(3);
        std::string val;
        assert(cache.size() == 0);
        assert(!cache.get("missing", val));

        cache.set("k1", "v1");
        cache.set("k2", "v2");
        assert(cache.size() == 2);
        assert(cache.get("k1", val) && val == "v1");
        assert(cache.get("k2", val) && val == "v2");
        std::cout << "[PASS] 1. basic set & get\n";
    }

    // 2. 满容淘汰（FIFO 顺序：最旧的被踢掉）
    {
        LruCache cache(3);
        cache.set("a", "1");
        cache.set("b", "2");
        cache.set("c", "3");
        cache.set("d", "4"); // 应淘汰最旧的 "a"

        std::string val;
        assert(cache.size() == 3);
        assert(!cache.get("a", val));
        assert(cache.get("b", val) && val == "2");
        assert(cache.get("c", val) && val == "3");
        assert(cache.get("d", val) && val == "4");
        std::cout << "[PASS] 2. evict oldest on full\n";
    }

    // 3. GET 刷新热点（被读过的 key 变最新，淘汰次旧的）
    {
        LruCache cache(3);
        cache.set("a", "1");
        cache.set("b", "2");
        cache.set("c", "3");

        std::string val;
        assert(cache.get("a", val) && val == "1"); // 顺序变为: a(热), c, b(冷)
        cache.set("d", "4");                       // 应淘汰 "b"，保留 "a"

        assert(cache.size() == 3);
        assert(!cache.get("b", val));
        assert(cache.get("a", val) && val == "1");
        assert(cache.get("c", val) && val == "3");
        assert(cache.get("d", val) && val == "4");
        std::cout << "[PASS] 3. get refreshes recency\n";
    }

    // 4. SET 覆写已有 key（更新值、不涨 size、且刷新热点）
    {
        LruCache cache(3);
        cache.set("a", "1");
        cache.set("b", "2");
        cache.set("c", "3");

        cache.set("a", "1_new"); // 覆写 "a" 并刷到最热，顺序: a, c, b
        assert(cache.size() == 3);

        cache.set("d", "4");     // 应淘汰 "b"，保留 "a"
        std::string val;
        assert(!cache.get("b", val));
        assert(cache.get("a", val) && val == "1_new");
        std::cout << "[PASS] 4. overwrite updates value & recency\n";
    }

    // 5. DEL 边界测试（存在 / 不存在 / 删除后释放名额）
    {
        LruCache cache(2);
        cache.set("a", "1");
        cache.set("b", "2");

        assert(cache.del("a") == true);
        assert(cache.del("a") == false); // 重复删返回 false
        assert(cache.del("nope") == false);
        assert(cache.size() == 1);

        std::string val;
        assert(!cache.get("a", val));
        cache.set("c", "3"); // 有空位，不应淘汰 "b"
        assert(cache.size() == 2);
        assert(cache.get("b", val) && val == "2");
        assert(cache.get("c", val) && val == "3");
        std::cout << "[PASS] 5. del & capacity reclaim\n";
    }

    // 6. 二进制安全（含 \0 的 key 和 value）
    {
        LruCache cache(4);
        std::string bin_key("k\0a", 3);
        std::string bin_val("v\0b\0c", 5);
        cache.set(bin_key, bin_val);

        std::string out;
        assert(cache.get(bin_key, out));
        assert(out == bin_val);
        assert(cache.del(bin_key));
        assert(!cache.get(bin_key, out));
        std::cout << "[PASS] 6. binary-safe key/value\n";
    }

    // 7. 默认定容 1024 条压测（写入 2000 条，验淘汰边界）
    {
        LruCache cache; // 默认 1024
        assert(cache.capacity() == 1024);

        for (int i = 0; i < 2000; ++i) {
            cache.set("key_" + std::to_string(i), "val_" + std::to_string(i));
        }
        assert(cache.size() == 1024);

        std::string val;
        // 0..975 应已被淘汰
        for (int i = 0; i < 976; ++i) {
            assert(!cache.get("key_" + std::to_string(i), val));
        }
        // 976..1999 应全部命中
        for (int i = 976; i < 2000; ++i) {
            assert(cache.get("key_" + std::to_string(i), val));
            assert(val == "val_" + std::to_string(i));
        }
        std::cout << "[PASS] 7. default 1024 capacity stress test\n";
    }

    std::cout << "ALL 7 LRU CACHE TESTS PASSED!\n";
    return 0;
}
