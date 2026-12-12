#pragma once

#include <cstddef>
#include <list>
#include <string>
#include <unordered_map>

namespace minikv {

// 定容 LRU 缓存（默认 1024 条），SET / GET / DEL 均为 O(1)
//
// 内存布局：
//   list_  (双向链表)：表头 begin() = 最近刚用过(最热)，表尾 back() = 最久没用(最冷/优先淘汰)
//   index_ (哈希表)  ：key -> 它在 list_ 里的节点迭代器
class LruCache {
public:
    static constexpr size_t kDefaultCapacity = 1024;

    struct Entry {
        std::string key;
        std::string value;
    };

    explicit LruCache(size_t capacity = kDefaultCapacity)
        : capacity_(capacity) {}

    // 1. GET：按 key 查 value
    // 步骤：
    //   1) auto it = index_.find(key); 没找到(it == index_.end()) 返回 false
    //   2) 用 list_.splice(list_.begin(), list_, it->second); 把该节点挪到表头(刷新热点)
    //   3) 把 it->second->value 赋给 out_value，返回 true
    bool get(const std::string& key, std::string& out_value) {
        // TODO
        auto it = index_.find(key);
        if(it == index_.end())return false;
        list_.splice(list_.begin(), list_, it->second);
        out_value = it->second->value;
        return true;
    }

    // 2. SET：写入或覆写 key -> value
    // 步骤：
    //   0) 防御边界：如果 capacity_ == 0，直接 return;
    //   1) auto it = index_.find(key);
    //   2) 如果已存在 (it != index_.end())：
    //        - 更新 it->second->value = value;
    //        - 用 list_.splice(list_.begin(), list_, it->second); 挪到表头
    //        - return;
    //   3) 如果不存在，且容量已满 (list_.size() >= capacity_)：
    //        - 先从哈希表删掉最旧的 key：index_.erase(list_.back().key);
    //        - 再弹出链表最旧的尾节点：list_.pop_back();
    //   4) 往链表头插入新节点：list_.push_front(Entry{key, value});
    //   5) 在哈希表登记它的迭代器：index_[key] = list_.begin();
    void set(const std::string& key, const std::string& value) {
        // TODO
        if(capacity_ == 0)return;
        auto it = index_.find(key);
        if(it != index_.end()){
            it->second->value = value;
            list_.splice(list_.begin(), list_, it->second);
            return;
        }
        else if(list_.size() >= capacity_){
            index_.erase(list_.back().key);
            list_.pop_back();
        }
        list_.push_front(Entry{key, value});
        index_[key] = list_.begin();

    }

    // 3. DEL：删除指定 key
    // 步骤：
    //   1) auto it = index_.find(key); 没找到(it == index_.end()) 返回 false
    //   2) 先从链表删节点：list_.erase(it->second);
    //   3) 再从哈希表删记录：index_.erase(it);  （顺序不能反！）
    //   4) 返回 true
    bool del(const std::string& key) {
        // TODO
        auto it = index_.find(key);
        if(it == index_.end())return false;
        list_.erase(it->second);
        index_.erase(it);
        return true;
    }

    size_t size() const { return list_.size(); }
    size_t capacity() const { return capacity_; }

private:
    size_t capacity_;
    std::list<Entry> list_;
    std::unordered_map<std::string, std::list<Entry>::iterator> index_;
};

} // namespace minikv
