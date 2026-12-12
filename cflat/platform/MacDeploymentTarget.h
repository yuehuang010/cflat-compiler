#pragma once

#include <cstdlib>
#include <string>
#if defined(__APPLE__)
#include <sys/utsname.h>
#include <llvm/Support/VersionTuple.h>
#include <llvm/TargetParser/Triple.h>
#endif

namespace cflat::platform
{
    /*
     * The deployment target clang++'s Darwin driver picks without -mmacos-version-min:
     * MACOSX_DEPLOYMENT_TARGET when set (malformed -> error), else the host triple's
     * darwin<kernel> version mapped by llvm::Triple::getMacOSXVersion (Darwin 25 -> 26.0.0).
     */
    struct MacDeployment
    {
        std::string version;
        std::string error;   // non-empty: MACOSX_DEPLOYMENT_TARGET is not a valid version
    };

    // Digits-and-dots check shared by the env value and the host-derived default.
    inline bool MacVersionValid(const std::string& value)
    {
        unsigned parts[3] = {};
        size_t component = 0;
        bool digit = false;
        for (char c : value)
        {
            if (c == '.' && digit && component < 2)
            {
                ++component;
                digit = false;
            }
            else if (c >= '0' && c <= '9')
            {
                parts[component] = parts[component] * 10 + (c - '0');
                if (parts[component] > 65535) return false;
                digit = true;
            }
            else return false;
        }
        return digit && parts[0] >= 10 && parts[1] < 100 && parts[2] < 100;
    }

    /*
     * The version clang++ picks with no MACOSX_DEPLOYMENT_TARGET: the host triple's darwin
     * kernel release mapped to a macOS version. Exposed so a caller can tell an explicit
     * value from the default (the core cache keys on explicit values only).
     */
    inline const std::string& MacHostDefaultVersion()
    {
        static const std::string version = []() -> std::string {
#if defined(__APPLE__)
            struct utsname host = {};
            if (uname(&host) == 0)
            {
                llvm::VersionTuple tuple;
                if (llvm::Triple(std::string("arm64-apple-darwin") + host.release)
                        .getMacOSXVersion(tuple))
                {
                    std::string v = std::to_string(tuple.getMajor()) + "."
                        + std::to_string(tuple.getMinor().value_or(0)) + "."
                        + std::to_string(tuple.getSubminor().value_or(0));
                    if (MacVersionValid(v)) return v;
                }
            }
            return "11.0.0";
#else
            return "11.0.0";
#endif
        }();
        return version;
    }

    inline const MacDeployment& MacDeploymentInfo()
    {
        static const MacDeployment info = []() -> MacDeployment {
#if !defined(__APPLE__)
            return {"11.0.0", {}};
#endif
            if (const char* env = std::getenv("MACOSX_DEPLOYMENT_TARGET"); env != nullptr && *env)
            {
                if (MacVersionValid(env)) return {env, {}};
                MacDeployment result;
                result.version = MacHostDefaultVersion();
                result.error = std::string("invalid version number in 'MACOSX_DEPLOYMENT_TARGET=")
                    + env + "'";
                return result;
            }
            return {MacHostDefaultVersion(), {}};
        }();
        return info;
    }

    inline const std::string& MacDeploymentVersion()
    {
        return MacDeploymentInfo().version;
    }
}
