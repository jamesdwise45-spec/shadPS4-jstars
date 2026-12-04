// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "jstars/m0/m0.h"

namespace Libraries::LibcInternal {

double PS4_SYSV_ABI internal_sin(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::sin(x);
}

float PS4_SYSV_ABI internal_sinf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return sinf(x);
}

double PS4_SYSV_ABI internal_cos(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::cos(x);
}

float PS4_SYSV_ABI internal_cosf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return cosf(x);
}

void PS4_SYSV_ABI internal_sincos(double x, double* sinp, double* cosp) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    *sinp = std::sin(x);
    *cosp = std::cos(x);
}

void PS4_SYSV_ABI internal_sincosf(float x, float* sinp, float* cosp) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    *sinp = sinf(x);
    *cosp = cosf(x);
}

double PS4_SYSV_ABI internal_tan(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::tan(x);
}

float PS4_SYSV_ABI internal_tanf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return tanf(x);
}

double PS4_SYSV_ABI internal_asin(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::asin(x);
}

float PS4_SYSV_ABI internal_asinf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return asinf(x);
}

double PS4_SYSV_ABI internal_acos(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::acos(x);
}

float PS4_SYSV_ABI internal_acosf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return acosf(x);
}

double PS4_SYSV_ABI internal_atan(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::atan(x);
}

float PS4_SYSV_ABI internal_atanf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return atanf(x);
}

double PS4_SYSV_ABI internal_atan2(double y, double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::atan2(y, x);
}

float PS4_SYSV_ABI internal_atan2f(float y, float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return atan2f(y, x);
}

double PS4_SYSV_ABI internal_exp(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::exp(x);
}

float PS4_SYSV_ABI internal_expf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return expf(x);
}

double PS4_SYSV_ABI internal_exp2(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::exp2(x);
}

float PS4_SYSV_ABI internal_exp2f(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::exp2f(x);
}

double PS4_SYSV_ABI internal_pow(double x, double y) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::pow(x, y);
}

float PS4_SYSV_ABI internal_powf(float x, float y) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return powf(x, y);
}

double PS4_SYSV_ABI internal_log(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::log(x);
}

float PS4_SYSV_ABI internal_logf(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return logf(x);
}

double PS4_SYSV_ABI internal_log10(double x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return std::log10(x);
}

float PS4_SYSV_ABI internal_log10f(float x) {
    JStars::M0::Count(JStars::M0::Ev::HostMath);
    return log10f(x);
}

void RegisterlibSceLibcInternalMath(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("H8ya2H00jbI", "libSceLibcInternal", 1, "libSceLibcInternal", internal_sin);
    LIB_FUNCTION("Q4rRL34CEeE", "libSceLibcInternal", 1, "libSceLibcInternal", internal_sinf);
    LIB_FUNCTION("2WE3BTYVwKM", "libSceLibcInternal", 1, "libSceLibcInternal", internal_cos);
    LIB_FUNCTION("-P6FNMzk2Kc", "libSceLibcInternal", 1, "libSceLibcInternal", internal_cosf);
    LIB_FUNCTION("jMB7EFyu30Y", "libSceLibcInternal", 1, "libSceLibcInternal", internal_sincos);
    LIB_FUNCTION("pztV4AF18iI", "libSceLibcInternal", 1, "libSceLibcInternal", internal_sincosf);
    LIB_FUNCTION("T7uyNqP7vQA", "libSceLibcInternal", 1, "libSceLibcInternal", internal_tan);
    LIB_FUNCTION("ZE6RNL+eLbk", "libSceLibcInternal", 1, "libSceLibcInternal", internal_tanf);
    LIB_FUNCTION("7Ly52zaL44Q", "libSceLibcInternal", 1, "libSceLibcInternal", internal_asin);
    LIB_FUNCTION("GZWjF-YIFFk", "libSceLibcInternal", 1, "libSceLibcInternal", internal_asinf);
    LIB_FUNCTION("JBcgYuW8lPU", "libSceLibcInternal", 1, "libSceLibcInternal", internal_acos);
    LIB_FUNCTION("QI-x0SL8jhw", "libSceLibcInternal", 1, "libSceLibcInternal", internal_acosf);
    LIB_FUNCTION("OXmauLdQ8kY", "libSceLibcInternal", 1, "libSceLibcInternal", internal_atan);
    LIB_FUNCTION("weDug8QD-lE", "libSceLibcInternal", 1, "libSceLibcInternal", internal_atanf);
    LIB_FUNCTION("HUbZmOnT-Dg", "libSceLibcInternal", 1, "libSceLibcInternal", internal_atan2);
    LIB_FUNCTION("EH-x713A99c", "libSceLibcInternal", 1, "libSceLibcInternal", internal_atan2f);
    LIB_FUNCTION("NVadfnzQhHQ", "libSceLibcInternal", 1, "libSceLibcInternal", internal_exp);
    LIB_FUNCTION("8zsu04XNsZ4", "libSceLibcInternal", 1, "libSceLibcInternal", internal_expf);
    LIB_FUNCTION("dnaeGXbjP6E", "libSceLibcInternal", 1, "libSceLibcInternal", internal_exp2);
    LIB_FUNCTION("wuAQt-j+p4o", "libSceLibcInternal", 1, "libSceLibcInternal", internal_exp2f);
    LIB_FUNCTION("9LCjpWyQ5Zc", "libSceLibcInternal", 1, "libSceLibcInternal", internal_pow);
    LIB_FUNCTION("1D0H2KNjshE", "libSceLibcInternal", 1, "libSceLibcInternal", internal_powf);
    LIB_FUNCTION("rtV7-jWC6Yg", "libSceLibcInternal", 1, "libSceLibcInternal", internal_log);
    LIB_FUNCTION("RQXLbdT2lc4", "libSceLibcInternal", 1, "libSceLibcInternal", internal_logf);
    LIB_FUNCTION("WuMbPBKN1TU", "libSceLibcInternal", 1, "libSceLibcInternal", internal_log10);
    LIB_FUNCTION("lhpd6Wk6ccs", "libSceLibcInternal", 1, "libSceLibcInternal", internal_log10f);
}

} // namespace Libraries::LibcInternal
