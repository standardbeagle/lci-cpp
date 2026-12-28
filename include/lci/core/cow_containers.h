#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/hash/hash.h>

namespace lci {

/// Containers for index generations. A copy costs one pointer per chunk, and
/// a write copies only the chunk it touches, so a generation shares with the
/// one before it everything that did not change.
///
/// Thread safety is the snapshots' (RCU): one writer fills a private copy and
/// publishes it, and what is published is never written again.

namespace cow_detail {

/// Names one container instance since it was last copied. A chunk may be
/// written only under the name it was made with. A copy renames both sides,
/// so neither writes what they share: whether the other one still reads it
/// could only be told by waiting for it.
class Owner {
  public:
    Owner() : id_(next()) {}
    Owner(const Owner& other) : id_(next()) { other.rename(); }
    Owner(Owner&& other) noexcept : id_(other.rename()) {}
    Owner& operator=(const Owner& other) {
        if (this != &other) other.rename();
        rename();
        return *this;
    }
    Owner& operator=(Owner&& other) noexcept {
        if (this != &other) {
            id_.store(other.rename(), std::memory_order_relaxed);
        }
        return *this;
    }
    uint64_t id() const { return id_.load(std::memory_order_relaxed); }

  private:
    static uint64_t next() {
        static std::atomic<uint64_t> last{0};
        return last.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    /// Returns the name it had.
    uint64_t rename() const {
        return id_.exchange(next(), std::memory_order_relaxed);
    }
    // Atomic: several threads may copy one published container at a time.
    mutable std::atomic<uint64_t> id_;
};

template <typename Data>
struct Chunk {
    uint64_t owner{};
    Data data;
};

template <typename Data>
using ChunkPtr = std::shared_ptr<Chunk<Data>>;

/// The chunk's data, copied first unless `owner` made it for itself.
template <typename Data>
Data& writable(ChunkPtr<Data>& chunk, const Owner& owner) {
    if (chunk == nullptr) {
        chunk = std::make_shared<Chunk<Data>>();
        chunk->owner = owner.id();
    } else if (chunk->owner != owner.id()) {
        chunk = std::make_shared<Chunk<Data>>(owner.id(), chunk->data);
    }
    return chunk->data;
}

}  // namespace cow_detail

/// A hash map in chunks. Reads as absl::flat_hash_map does; a value is
/// written through operator[] or find_mutable, never through an iterator.
/// Any write may move the values, as in flat_hash_map. `kEntriesPerChunk` is
/// how many entries one write may copy with the one it touches: few when a
/// value is large.
template <typename K, typename V, size_t kEntriesPerChunk = 32>
class CowMap {
    using Data = absl::flat_hash_map<K, V>;
    using ChunkPtr = cow_detail::ChunkPtr<Data>;

  public:
    using value_type = typename Data::value_type;

    class const_iterator {
      public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = typename Data::value_type;
        using difference_type = std::ptrdiff_t;
        using pointer = const value_type*;
        using reference = const value_type&;

        const_iterator() = default;
        reference operator*() const { return *at_; }
        pointer operator->() const { return &*at_; }
        const_iterator& operator++() {
            ++at_;
            skip_to_value();
            return *this;
        }
        const_iterator operator++(int) {
            const_iterator before = *this;
            ++*this;
            return before;
        }
        friend bool operator==(const const_iterator& a,
                               const const_iterator& b) {
            return a.chunk_ == b.chunk_ &&
                   (a.chunk_ == a.end_ || a.at_ == b.at_);
        }

      private:
        friend class CowMap;
        const_iterator(const ChunkPtr* chunk, const ChunkPtr* end)
            : chunk_(chunk), end_(end) {
            open_chunk();
        }
        const_iterator(const ChunkPtr* chunk, const ChunkPtr* end,
                       typename Data::const_iterator at)
            : chunk_(chunk), end_(end), at_(at) {}

        void open_chunk() {
            while (chunk_ != end_ &&
                   (*chunk_ == nullptr || (*chunk_)->data.empty())) {
                ++chunk_;
            }
            if (chunk_ != end_) at_ = std::as_const((*chunk_)->data).begin();
        }
        void skip_to_value() {
            if (at_ != std::as_const((*chunk_)->data).end()) return;
            ++chunk_;
            open_chunk();
        }

        const ChunkPtr* chunk_{};
        const ChunkPtr* end_{};
        typename Data::const_iterator at_{};
    };

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    const_iterator begin() const {
        return {chunks_.data(), chunks_.data() + chunks_.size()};
    }
    const_iterator end() const {
        const ChunkPtr* end = chunks_.data() + chunks_.size();
        return {end, end};
    }

    template <typename Key>
    const_iterator find(const Key& key) const {
        if (size_ == 0) return end();
        const ChunkPtr& chunk = chunks_[chunk_of(key)];
        if (chunk == nullptr) return end();
        const auto at = std::as_const(chunk->data).find(key);
        if (at == std::as_const(chunk->data).end()) return end();
        return {&chunk, chunks_.data() + chunks_.size(), at};
    }
    template <typename Key>
    bool contains(const Key& key) const {
        return find(key) != end();
    }

    /// The value to write to, or null when there is none.
    template <typename Key>
    V* find_mutable(const Key& key) {
        if (!contains(key)) return nullptr;
        Data& data = writable(chunks_[chunk_of(key)]);
        return &data.find(key)->second;
    }

    template <typename Key, typename... Args>
    std::pair<V*, bool> try_emplace(Key&& key, Args&&... args) {
        grow_for(size_ + 1);
        Data& data = writable(chunks_[chunk_of(key)]);
        const auto [at, inserted] = data.try_emplace(
            std::forward<Key>(key), std::forward<Args>(args)...);
        size_ += inserted ? 1 : 0;
        return {&at->second, inserted};
    }
    template <typename Key>
    V& operator[](Key&& key) {
        return *try_emplace(std::forward<Key>(key)).first;
    }

    template <typename Key>
    size_t erase(const Key& key) {
        if (!contains(key)) return 0;
        writable(chunks_[chunk_of(key)]).erase(key);
        --size_;
        return 1;
    }

    void clear() {
        chunks_.clear();
        size_ = 0;
    }
    void reserve(size_t size) { grow_for(size); }

    /// Chunks in all, and those `other` holds too. For tests and diagnostics.
    std::pair<size_t, size_t> chunks_shared_with(const CowMap& other) const {
        size_t used = 0;
        size_t shared = 0;
        for (size_t i = 0; i < chunks_.size(); ++i) {
            if (chunks_[i] == nullptr) continue;
            ++used;
            shared += i < other.chunks_.size() && chunks_[i] == other.chunks_[i];
        }
        return {used, shared};
    }

  private:
    template <typename Key>
    size_t chunk_of(const Key& key) const {
        // The top bits: the chunk's own table spreads by the low ones.
        const size_t hash = typename Data::hasher{}(key);
        const int bits = std::countr_zero(chunks_.size());
        return bits == 0 ? 0 : hash >> (sizeof(size_t) * 8 - bits);
    }

    Data& writable(ChunkPtr& chunk) {
        return cow_detail::writable(chunk, owner_);
    }

    void grow_for(size_t size) {
        if (size <= chunks_.size() * kEntriesPerChunk) return;
        size_t count = chunks_.empty() ? 1 : chunks_.size();
        while (size > count * kEntriesPerChunk) count *= 4;
        // Counted anew on the way, so that a throw leaves a map that is
        // sound, though without the entries not yet moved.
        std::vector<ChunkPtr> before = std::move(chunks_);
        chunks_.clear();
        size_ = 0;
        chunks_.assign(count, nullptr);
        for (ChunkPtr& chunk : before) {
            if (chunk == nullptr) continue;
            const bool own = chunk->owner == owner_.id();
            for (auto& [key, value] : chunk->data) {
                Data& data = writable(chunks_[chunk_of(key)]);
                // Copied first: flat_hash_map counts an entry whose
                // construction throws.
                K new_key(key);
                V new_value = own ? V(std::move(value)) : V(value);
                data.try_emplace(std::move(new_key), std::move(new_value));
                ++size_;
            }
            chunk.reset();
        }
    }

    std::vector<ChunkPtr> chunks_;  // a power of two of them, or none
    size_t size_{};
    cow_detail::Owner owner_;
};

/// A vector in chunks. An element keeps its address until its chunk is
/// written after a copy, or the element is popped.
template <typename T>
class CowVector {
    using Data = std::vector<T>;
    using ChunkPtr = cow_detail::ChunkPtr<Data>;

  public:
    using value_type = T;

    class const_iterator {
      public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = const T*;
        using reference = const T&;

        const_iterator() = default;
        const_iterator(const CowVector* of, size_t at) : of_(of), at_(at) {}
        reference operator*() const { return (*of_)[at_]; }
        pointer operator->() const { return &(*of_)[at_]; }
        const_iterator& operator++() {
            ++at_;
            return *this;
        }
        const_iterator operator++(int) { return {of_, at_++}; }
        friend bool operator==(const const_iterator&,
                               const const_iterator&) = default;

      private:
        const CowVector* of_{};
        size_t at_{};
    };

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const_iterator begin() const { return {this, 0}; }
    const_iterator end() const { return {this, size_}; }

    const T& operator[](size_t i) const {
        return chunks_[i / kPerChunk]->data[i % kPerChunk];
    }
    const T& back() const { return (*this)[size_ - 1]; }

    /// Element `i`, to write to.
    T& mutable_at(size_t i) {
        return cow_detail::writable(chunks_[i / kPerChunk],
                                    owner_)[i % kPerChunk];
    }

    template <typename... Args>
    T& emplace_back(Args&&... args) {
        // A new chunk goes in last: a throw before leaves all as it was.
        ChunkPtr fresh;
        const bool full = size_ % kPerChunk == 0;
        Data& data =
            cow_detail::writable(full ? fresh : chunks_.back(), owner_);
        if (data.capacity() < kPerChunk) data.reserve(kPerChunk);
        data.emplace_back(std::forward<Args>(args)...);
        if (full) chunks_.push_back(std::move(fresh));
        ++size_;
        return data.back();
    }
    void push_back(T value) { emplace_back(std::move(value)); }

    void pop_back() {
        if (size_ % kPerChunk == 1) {
            chunks_.pop_back();
        } else {
            cow_detail::writable(chunks_.back(), owner_).pop_back();
        }
        --size_;
    }

    void clear() {
        chunks_.clear();
        size_ = 0;
    }
    void reserve(size_t size) {
        chunks_.reserve((size + kPerChunk - 1) / kPerChunk);
    }
    size_t capacity() const { return chunks_.capacity() * kPerChunk; }

    /// See CowMap::chunks_shared_with.
    std::pair<size_t, size_t> chunks_shared_with(const CowVector& other) const {
        size_t shared = 0;
        for (size_t i = 0; i < chunks_.size(); ++i) {
            shared += i < other.chunks_.size() && chunks_[i] == other.chunks_[i];
        }
        return {chunks_.size(), shared};
    }

  private:
    static constexpr size_t kPerChunk = 32;

    std::vector<ChunkPtr> chunks_;
    size_t size_{};
    cow_detail::Owner owner_;
};

}  // namespace lci
