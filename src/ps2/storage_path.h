/*
    NooDS-PS2 platform path helpers
    Copyright 2026 NooDS-PS2 contributors
*/
#ifndef NOODS_PS2_STORAGE_PATH_H
#define NOODS_PS2_STORAGE_PATH_H

#include <string>

namespace Ps2StoragePath
{
// The loader must already have mounted the device. HostFS paths (including
// SAF document URIs) retain their own transport; disc boots retain CDFS.
inline std::string bootDirectory(const char *launch)
{
    if (!launch || !*launch) return "";
    const std::string path(launch);
    const auto colon = path.find(':');
    if (colon == std::string::npos || path.compare(0,5,"host:") == 0 ||
        path.compare(0,5,"cdfs:") == 0 || path.compare(0,5,"cdrom") == 0)
        return "";
    const auto slash = path.find_last_of("/\\");
    return slash != std::string::npos && slash > colon ?
        path.substr(0,slash+1) : path.substr(0,colon+1);
}

inline std::string resolveArgument(const char *argument, const std::string &directory)
{
    if (!argument || !*argument) return directory.empty() ? "host:game.nds" : directory+"game.nds";
    std::string path(argument);
    if (path.find(':') != std::string::npos) return path;
    return (directory.empty() ? std::string("host:") : directory) + path;
}
}
#endif
