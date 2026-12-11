// SPDX-License-Identifier: GPL-2.0-or-later
//
// Mutex<T> / RwLock<T>: the shape of Rust's parking_lot locks over the C++
// standard ones.  parking_lot guards the data itself, so the data lives inside
// the lock here too and the guards hand it back:
//
//   ovl::Mutex<Foo> m{Foo{...}};
//   { auto g = m.lock(); g->bar(); }   // MutexGuard<Foo>, unlocks at scope exit
//   auto seen = m.lock()->counter;     // no unlock() call anywhere (Rust shape)

#pragma once

#include <mutex>
#include <shared_mutex>
#include <utility>

namespace ovl {

/// Guard handed out by Mutex<T>::lock(); Rust: `MutexGuard<'_, T>`.
// C++: `Mutex::try_lock` is not provided: Rust's returns an Option<MutexGuard>,
// which a C++ guard cannot express as safely, and nothing outside Rust's tests
// calls it.
template <typename T>
class MutexGuard {
public:
    MutexGuard(std::unique_lock<std::mutex> lock, T *data) : lock_(std::move(lock)), data_(data) {}

    T *operator->() const { return data_; }
    T &operator*() const { return *data_; }
    T *get() const { return data_; }

    void unlock() { lock_.unlock(); }

private:
    std::unique_lock<std::mutex> lock_;
    T *data_;
};

/// Guard handed out by RwLock<T>::read(); Rust: `RwLockReadGuard<'_, T>`.
template <typename T>
class RwLockReadGuard {
public:
    RwLockReadGuard(std::shared_lock<std::shared_mutex> lock, const T *data)
        : lock_(std::move(lock)), data_(data) {}

    const T *operator->() const { return data_; }
    const T &operator*() const { return *data_; }
    const T *get() const { return data_; }

    /// Rust: `drop(guard)` in the middle of a scope; the guard is inert after.
    void unlock() { lock_.unlock(); }

private:
    std::shared_lock<std::shared_mutex> lock_;
    const T *data_;
};

/// Guard handed out by RwLock<T>::write(); Rust: `RwLockWriteGuard<'_, T>`.
template <typename T>
class RwLockWriteGuard {
public:
    RwLockWriteGuard(std::unique_lock<std::shared_mutex> lock, T *data)
        : lock_(std::move(lock)), data_(data) {}

    T *operator->() const { return data_; }
    T &operator*() const { return *data_; }
    T *get() const { return data_; }

    /// Rust: `drop(guard)` in the middle of a scope; the guard is inert after.
    void unlock() { lock_.unlock(); }

private:
    std::unique_lock<std::shared_mutex> lock_;
    T *data_;
};

/// Rust: `parking_lot::Mutex<T>`.
template <typename T>
class Mutex {
public:
    Mutex() = default;
    explicit Mutex(T value) : data_(std::move(value)) {}

    Mutex(const Mutex &) = delete;
    Mutex &operator=(const Mutex &) = delete;

    MutexGuard<T> lock() { return MutexGuard<T>(std::unique_lock<std::mutex>(mutex_), &data_); }

    /// Rust: `Mutex::get_mut`.
    T &get_mut() { return data_; }
    /// Rust: `Mutex::into_inner`.
    T into_inner() { return std::move(data_); }

private:
    std::mutex mutex_;
    T data_;
};

/// Rust: `parking_lot::RwLock<T>`.
template <typename T>
class RwLock {
public:
    RwLock() = default;
    explicit RwLock(T value) : data_(std::move(value)) {}

    RwLock(const RwLock &) = delete;
    RwLock &operator=(const RwLock &) = delete;

    RwLockReadGuard<T> read() {
        return RwLockReadGuard<T>(std::shared_lock<std::shared_mutex>(mutex_), &data_);
    }
    RwLockWriteGuard<T> write() {
        return RwLockWriteGuard<T>(std::unique_lock<std::shared_mutex>(mutex_), &data_);
    }

    /// Rust: `RwLock::get_mut`.
    T &get_mut() { return data_; }
    /// Rust: `RwLock::into_inner`.
    T into_inner() { return std::move(data_); }

private:
    std::shared_mutex mutex_;
    T data_;
};

}  // namespace ovl
