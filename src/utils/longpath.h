/*
 * SPDX-FileCopyrightText:
 * 2026 Erik Sundén
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef CSTITCH_LONGPATH_H
#define CSTITCH_LONGPATH_H

#include <filesystem>
#include <string>

namespace CStitch {

// Windows only opens paths of 260 characters or more (248 for folders) with the prefix "\\?\". Use
// this to access a file, and the original path in messages.
inline std::filesystem::path longPath(const std::filesystem::path &path)
{
#ifdef _WIN32
    std::error_code error;
    const std::wstring text = std::filesystem::absolute(path, error).native();
    if (error || text.size() < 248 || text.starts_with(L"\\\\?\\")) {
        return path;
    }
    return text.starts_with(L"\\\\") ? L"\\\\?\\UNC" + text.substr(1) : L"\\\\?\\" + text;
#else
    return path;
#endif
}

} // namespace CStitch

#endif // CSTITCH_LONGPATH_H
