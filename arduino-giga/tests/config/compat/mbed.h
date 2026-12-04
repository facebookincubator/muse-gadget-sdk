/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
/* Host-only test shim; never included by an Arduino build. */
#pragma once
#include <mutex>
namespace rtos { class Mutex { std::mutex mutex; public: void lock(){mutex.lock();} void unlock(){mutex.unlock();} }; }
