#pragma once

// A std::vector shared between copies until one of them writes.
//
// A mesh's arrays are the largest thing hdClaude holds on the host, and every
// publication used to copy all of them: the scene store keeps each rprim's
// prototype, and a snapshot -- the immutable scene handed to the renderer --
// took its own copy of every one, so the host held the scene's geometry twice
// at every publication and spent the time copying it whenever a light moved.
// With the arrays shared, a snapshot costs a pointer per array, and the one
// thing a snapshot does write -- a mesh's per-triangle materials, resolved
// from its subsets -- copies that array alone.
//
// Reading looks like a std::vector: size(), data(), operator[], iteration, and
// a conversion to `const std::vector<T>&` for anything that takes one -- and
// is read-only even through a non-const object, so reading a shared array can
// never copy it. Writing an element goes through Mutable(), which makes the
// array this object's own first if it is shared; so does every member that
// changes the size. A write therefore never shows through another copy.
//
// Thread safety is a std::shared_ptr's: copies may be read, copied and
// destroyed on different threads at once, and one object is written by one
// thread at a time.
//
// ContentHash() is computed once per array and kept with it, so asking again
// whether an unchanged mesh changed costs nothing: every publication
// fingerprints every prototype, several times over, and hashed all of the
// scene's geometry byte by byte each time. Every mutating member forgets the
// hash. A reference taken from Mutable() must therefore not be written
// through after ContentHash() has been asked -- take it again.

#include "hdclaude/core/hash.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

namespace hdclaude {

template <typename T>
class SharedVector {
  public:
    using value_type = T;
    using size_type = std::size_t;
    using const_iterator = typename std::vector<T>::const_iterator;

    SharedVector() = default;
    SharedVector(std::vector<T> values)   // NOLINT: implicit, as a vector is
        : _data(values.empty() ? nullptr : std::make_shared<Block>(std::move(values)))
    {
    }
    SharedVector(std::initializer_list<T> values) : SharedVector(std::vector<T>(values)) {}
    SharedVector(size_type count, const T& value = T())
        : SharedVector(std::vector<T>(count, value))
    {
    }
    template <typename Iterator,
              typename = decltype(*std::declval<Iterator>(), ++std::declval<Iterator&>())>
    SharedVector(Iterator first, Iterator last) : SharedVector(std::vector<T>(first, last))
    {
    }

    SharedVector& operator=(std::vector<T> values)
    {
        *this = SharedVector(std::move(values));
        return *this;
    }
    // A braced list converts to a vector and to a SharedVector alike, so
    // without its own overload `v = {1, 2}` is ambiguous (GCC rejects it).
    SharedVector& operator=(std::initializer_list<T> values)
    {
        *this = SharedVector(values);
        return *this;
    }

    // --- Reading ---------------------------------------------------------------

    /// The array, for anything that takes a `const std::vector<T>&`.
    const std::vector<T>& Get() const { return _data ? _data->values : Empty(); }
    operator const std::vector<T>&() const { return Get(); }   // NOLINT

    size_type size() const { return _data ? _data->values.size() : 0; }
    bool empty() const { return size() == 0; }
    const T* data() const { return _data ? _data->values.data() : nullptr; }
    const T& operator[](size_type i) const { return _data->values[i]; }
    const T& front() const { return _data->values.front(); }
    const T& back() const { return _data->values.back(); }
    const_iterator begin() const { return Get().begin(); }
    const_iterator end() const { return Get().end(); }
    const_iterator cbegin() const { return Get().begin(); }
    const_iterator cend() const { return Get().end(); }
    size_type capacity() const { return _data ? _data->values.capacity() : 0; }

    /// `HashArray` of the array's bytes, kept with the array once computed; a
    /// fixed value for an empty one.
    std::uint64_t ContentHash() const
    {
        if (!_data || _data->values.empty()) {
            return 0x84222325cbf29ce4ULL;
        }
        std::uint64_t hash = _data->hash.load(std::memory_order_acquire);
        if (hash == 0) {
            hash = HashArray(_data->values.data(), _data->values.size() * sizeof(T));
            hash = hash == 0 ? 1 : hash;
            _data->hash.store(hash, std::memory_order_release);
        }
        return hash;
    }

    /// Whether `other` holds this very array, not merely equal values: what a
    /// cache keyed on the array can be keyed on.
    bool SharesWith(const SharedVector& other) const { return _data == other._data; }
    /// The array's identity, or null for an empty one.
    const void* Identity() const { return _data.get(); }

    friend bool operator==(const SharedVector& a, const SharedVector& b)
    {
        return a._data == b._data || a.Get() == b.Get();
    }
    friend bool operator!=(const SharedVector& a, const SharedVector& b) { return !(a == b); }

    // --- Writing: each makes the array this object's own first -------------------

    /// The array to write, this object's own. Take it once for a loop of
    /// writes rather than once per element.
    std::vector<T>& Mutable()
    {
        if (!_data) {
            _data = std::make_shared<Block>(std::vector<T>());
        } else if (_data.use_count() > 1) {
            _data = std::make_shared<Block>(_data->values);
        } else {
            _data->hash.store(0, std::memory_order_relaxed);
        }
        return _data->values;
    }

    void clear() { _data.reset(); }
    void reserve(size_type count) { Mutable().reserve(count); }
    void resize(size_type count) { Mutable().resize(count); }
    void resize(size_type count, const T& value) { Mutable().resize(count, value); }
    void push_back(const T& value) { Mutable().push_back(value); }
    void push_back(T&& value) { Mutable().push_back(std::move(value)); }
    template <typename... Arguments>
    T& emplace_back(Arguments&&... arguments)
    {
        return Mutable().emplace_back(std::forward<Arguments>(arguments)...);
    }
    template <typename Iterator>
    void assign(Iterator first, Iterator last) { Mutable().assign(first, last); }
    void assign(size_type count, const T& value) { Mutable().assign(count, value); }
    template <typename... Arguments>
    typename std::vector<T>::iterator insert(const_iterator position,
                                             Arguments&&... arguments)
    {
        // `position` may be into the shared array: carried across as an offset.
        const auto offset = position - Get().begin();
        std::vector<T>& own = Mutable();
        return own.insert(own.begin() + offset, std::forward<Arguments>(arguments)...);
    }
    // A braced list cannot be deduced into the pack above.
    typename std::vector<T>::iterator insert(const_iterator position,
                                             std::initializer_list<T> values)
    {
        const auto offset = position - Get().begin();
        std::vector<T>& own = Mutable();
        return own.insert(own.begin() + offset, values);
    }
    void shrink_to_fit()
    {
        if (_data) {
            Mutable().shrink_to_fit();
        }
    }
    void swap(SharedVector& other) noexcept { _data.swap(other._data); }

  private:
    static const std::vector<T>& Empty()
    {
        static const std::vector<T> empty;
        return empty;
    }

    struct Block {
        explicit Block(std::vector<T> v) : values(std::move(v)) {}
        std::vector<T> values;
        /// ContentHash, or zero until it is asked for.
        mutable std::atomic<std::uint64_t> hash{0};
    };
    std::shared_ptr<Block> _data;
};

}  // namespace hdclaude
