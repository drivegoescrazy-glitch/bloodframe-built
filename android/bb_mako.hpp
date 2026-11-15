#pragma once
#include "bb_lsfg.h"
#include "lsfg_backend.hpp"
#include <string>
namespace BbMako {
LSFG::BackendDiagnostics initialize(const BbLsfgConfig&, const char* model_path, BbLsfgInfo*);
int create(AHardwareBuffer*, AHardwareBuffer*, AHardwareBuffer* const*, uint32_t, uint32_t, uint32_t, int32_t);
void present(int, int input_fd, uint32_t count, BbLsfgPresent* out);
bool syncFd();
/// FP16 runs in Bloodframe's analysis passes (the released blend is always FP32).
bool half();
/// What runs and why, for the log.
std::string reason();
bool wait(int, uint64_t);
void destroy(int);
void shutdown();
}
