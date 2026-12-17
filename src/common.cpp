#include "common.h"

#include <cstdarg>
#include <cwctype>

namespace {

bool CreateDirectoryDeep(const std::wstring& path) {
    if (path.empty() || DirectoryExists(path)) {
        return true;
    }

    const std::size_t sep = path.find_last_of(L"\\/");
    if (sep != std::wstring::npos) {
        const std::wstring parent = path.substr(0, sep);
        if (!parent.empty() && !DirectoryExists(parent) && !CreateDirectoryDeep(parent)) {
            return false;
        }
    }

    if (::CreateDirectoryW(path.c_str(), nullptr)) {
        return true;
    }

    return GetLastError() == ERROR_ALREADY_EXISTS;
}

void AppendFilesRecursive(const std::wstring& rootPath, std::vector<std::wstring>& files) {
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = JoinPath(rootPath, L"*");
    HANDLE findHandle = ::FindFirstFileW(pattern.c_str(), &data);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L"..") {
            continue;
        }

        const std::wstring fullPath = JoinPath(rootPath, name);
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            AppendFilesRecursive(fullPath, files);
        } else {
            files.push_back(fullPath);
        }
    } while (::FindNextFileW(findHandle, &data));

    ::FindClose(findHandle);
}

bool DeleteDirectoryDeep(const std::wstring& rootPath) {
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = JoinPath(rootPath, L"*");
    HANDLE findHandle = ::FindFirstFileW(pattern.c_str(), &data);
    if (findHandle != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = data.cFileName;
            if (name == L"." || name == L"..") {
                continue;
            }

            const std::wstring fullPath = JoinPath(rootPath, name);
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                DeleteDirectoryDeep(fullPath);
            } else {
                ::SetFileAttributesW(fullPath.c_str(), FILE_ATTRIBUTE_NORMAL);
                ::DeleteFileW(fullPath.c_str());
            }
        } while (::FindNextFileW(findHandle, &data));

        ::FindClose(findHandle);
    }

    ::SetFileAttributesW(rootPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    return ::RemoveDirectoryW(rootPath.c_str()) != FALSE;
}

}  // namespace

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }

    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }

    std::wstring output(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &output[0], length);
    return output;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }

    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }

    std::string output(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &output[0], length, nullptr, nullptr);
    return output;
}

std::wstring Trim(const std::wstring& value) {
    const std::wstring whitespace = L" \t\r\n";
    const std::size_t start = value.find_first_not_of(whitespace);
    if (start == std::wstring::npos) {
        return std::wstring();
    }

    const std::size_t end = value.find_last_not_of(whitespace);
    return value.substr(start, end - start + 1);
}

std::string Trim(const std::string& value) {
    const std::string whitespace = " \t\r\n";
    const std::size_t start = value.find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return std::string();
    }

    const std::size_t end = value.find_last_not_of(whitespace);
    return value.substr(start, end - start + 1);
}

std::wstring ToLowerCopy(const std::wstring& value) {
    std::wstring output = value;
    std::transform(output.begin(), output.end(), output.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return output;
}

std::wstring ReplaceAll(std::wstring text, const std::wstring& from, const std::wstring& to) {
    if (from.empty()) {
        return text;
    }

    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::wstring::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::string ReplaceAll(std::string text, const std::string& from, const std::string& to) {
    if (from.empty()) {
        return text;
    }

    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::wstring JsonEscape(const std::wstring& value) {
    std::wstring output;
    output.reserve(value.size() + 8);
    for (wchar_t ch : value) {
        switch (ch) {
            case L'\\': output += L"\\\\"; break;
            case L'"': output += L"\\\""; break;
            case L'\r': output += L"\\r"; break;
            case L'\n': output += L"\\n"; break;
            case L'\t': output += L"\\t"; break;
            default:
                output.push_back(ch);
                break;
        }
    }
    return output;
}

std::string HtmlEscape(const std::string& value) {
    std::string output = value;
    output = ReplaceAll(output, "&", "&amp;");
    output = ReplaceAll(output, "<", "&lt;");
    output = ReplaceAll(output, ">", "&gt;");
    output = ReplaceAll(output, "\"", "&quot;");
    output = ReplaceAll(output, "'", "&#39;");
    return output;
}

std::string UrlEncode(const std::string& value) {
    std::ostringstream out;
    out << std::hex << std::uppercase;
    for (unsigned char ch : value) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out << static_cast<char>(ch);
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return out.str();
}

std::wstring SanitizeFileName(const std::wstring& value) {
    std::wstring output;
    output.reserve(value.size());
    for (wchar_t ch : value) {
        switch (ch) {
            case L'<':
            case L'>':
            case L':':
            case L'"':
            case L'/':
            case L'\\':
            case L'|':
            case L'?':
            case L'*':
                output.push_back(L'_');
                break;
            default:
                output.push_back(ch);
                break;
        }
    }
    output = Trim(output);
    if (output.empty()) {
        return L"Printer";
    }
    return output;
}

std::wstring GetModuleDirectory() {
    wchar_t pathBuffer[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, pathBuffer, MAX_PATH);
    std::wstring modulePath = pathBuffer;
    const std::size_t sep = modulePath.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return modulePath;
    }
    return modulePath.substr(0, sep);
}

std::wstring JoinPath(const std::wstring& left, const std::wstring& right) {
    if (left.empty()) {
        return right;
    }
    if (right.empty()) {
        return left;
    }
    if (left.back() == L'\\' || left.back() == L'/') {
        return left + right;
    }
    return left + L"\\" + right;
}

bool FileExists(const std::wstring& path) {
    DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirectoryExists(const std::wstring& path) {
    DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool EnsureDirectory(const std::wstring& path) {
    return CreateDirectoryDeep(path);
}

bool DeleteDirectoryTree(const std::wstring& path) {
    if (!DirectoryExists(path)) {
        return true;
    }
    return DeleteDirectoryDeep(path);
}

bool CopyFileOverwrite(const std::wstring& sourcePath, const std::wstring& destPath) {
    const std::size_t sep = destPath.find_last_of(L"\\/");
    if (sep != std::wstring::npos) {
        EnsureDirectory(destPath.substr(0, sep));
    }
    return ::CopyFileW(sourcePath.c_str(), destPath.c_str(), FALSE) != FALSE;
}

std::vector<std::wstring> EnumerateFilesRecursive(const std::wstring& rootPath) {
    std::vector<std::wstring> files;
    if (!DirectoryExists(rootPath)) {
        return files;
    }
    AppendFilesRecursive(rootPath, files);
    return files;
}

// --- Native ZIP writer (stored entries + CRC32) ---------------------------
// Replaces the former PowerShell + Shell.Application (zipfldr) approach,
// which is unreliable on Windows 7 (PowerShell 2.0). Pure Win32, works on
// Windows 7 through Windows 11 with identical behaviour.

namespace {

void AppendLe16(std::string& buffer, unsigned short value) {
    buffer.push_back(static_cast<char>(value & 0xFF));
    buffer.push_back(static_cast<char>((value >> 8) & 0xFF));
}

void AppendLe32(std::string& buffer, unsigned int value) {
    buffer.push_back(static_cast<char>(value & 0xFF));
    buffer.push_back(static_cast<char>((value >> 8) & 0xFF));
    buffer.push_back(static_cast<char>((value >> 16) & 0xFF));
    buffer.push_back(static_cast<char>((value >> 24) & 0xFF));
}

// Feeds bytes into a running CRC-32 (ZIP) state. Start with 0xFFFFFFFF,
// finish with a final XOR of 0xFFFFFFFF.
unsigned int Crc32Feed(unsigned int state, const unsigned char* data, std::size_t size) {
    static unsigned int table[256];
    static bool initialized = false;
    if (!initialized) {
        for (unsigned int i = 0; i < 256; ++i) {
            unsigned int c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        initialized = true;
    }
    unsigned int c = state;
    for (std::size_t i = 0; i < size; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c;
}

} // namespace

bool WriteZipArchiveForDirectory(const std::wstring& sourceDirectory,
                                 const std::wstring& zipPath,
                                 std::wstring* errorText) {
    if (!DirectoryExists(sourceDirectory)) {
        if (errorText) {
            *errorText = L"ZIP source folder does not exist.";
        }
        return false;
    }

    const std::vector<std::wstring> files = EnumerateFilesRecursive(sourceDirectory);
    if (files.empty()) {
        if (errorText) {
            *errorText = L"No files were found for ZIP packaging.";
        }
        return false;
    }

    SYSTEMTIME systemTime;
    ::GetLocalTime(&systemTime);
    const unsigned short dosTime = static_cast<unsigned short>(
        ((systemTime.wHour & 0x1F) << 11) | ((systemTime.wMinute & 0x3F) << 5) |
        ((systemTime.wSecond / 2) & 0x1F));
    const unsigned short dosDate = static_cast<unsigned short>(
        (((std::max(1980, static_cast<int>(systemTime.wYear)) - 1980) & 0x7F) << 9) |
        ((systemTime.wMonth & 0x0F) << 5) | (systemTime.wDay & 0x1F));

    std::ofstream out(zipPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (errorText) {
            *errorText = L"Unable to create the ZIP archive file.";
        }
        return false;
    }

    struct CentralRecord {
        std::string name;
        unsigned int crc = 0;
        unsigned int size = 0;
        unsigned int offset = 0;
        unsigned short flags = 0;
    };
    std::vector<CentralRecord> central;
    unsigned int currentOffset = 0;
    std::vector<unsigned char> data;

    for (const std::wstring& filePath : files) {
        if (filePath.size() <= sourceDirectory.size()) {
            continue;
        }
        std::wstring relative = filePath.substr(sourceDirectory.size());
        while (!relative.empty() && (relative.front() == L'\\' || relative.front() == L'/')) {
            relative.erase(relative.begin());
        }
        if (relative.empty()) {
            continue;
        }
        for (wchar_t& ch : relative) {
            if (ch == L'\\') {
                ch = L'/';
            }
        }

        const std::string nameUtf8 = WideToUtf8(relative);
        const bool nonAscii = std::any_of(nameUtf8.begin(), nameUtf8.end(),
                                          [](unsigned char c) { return c >= 0x80; });
        const unsigned short flags = nonAscii ? 0x0800u : 0u; // bit 11: UTF-8 name

        HANDLE handle = ::CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            out.close();
            if (errorText) {
                *errorText = L"Failed to open file for ZIP packaging: " + relative;
            }
            return false;
        }
        DWORD highSize = 0;
        const DWORD lowSize = ::GetFileSize(handle, &highSize);
        if (lowSize == INVALID_FILE_SIZE || highSize != 0) {
            ::CloseHandle(handle);
            out.close();
            if (errorText) {
                *errorText = L"File too large for ZIP packaging: " + relative;
            }
            return false;
        }
        data.resize(static_cast<std::size_t>(lowSize));
        DWORD totalRead = 0;
        while (totalRead < lowSize) {
            DWORD readBytes = 0;
            if (!::ReadFile(handle, data.data() + totalRead, lowSize - totalRead, &readBytes, nullptr) ||
                readBytes == 0) {
                ::CloseHandle(handle);
                out.close();
                if (errorText) {
                    *errorText = L"Failed to read file for ZIP packaging: " + relative;
                }
                return false;
            }
            totalRead += readBytes;
        }
        ::CloseHandle(handle);

        unsigned int crcState = Crc32Feed(0xFFFFFFFFu, data.data(), data.size());
        const unsigned int crc = crcState ^ 0xFFFFFFFFu;
        const unsigned int size = static_cast<unsigned int>(data.size());

        CentralRecord record;
        record.name = nameUtf8;
        record.crc = crc;
        record.size = size;
        record.offset = currentOffset;
        record.flags = flags;

        std::string localHeader;
        AppendLe32(localHeader, 0x04034b50u);          // local file header signature
        AppendLe16(localHeader, 20);                   // version needed to extract
        AppendLe16(localHeader, flags);
        AppendLe16(localHeader, 0);                    // method: stored
        AppendLe16(localHeader, dosTime);
        AppendLe16(localHeader, dosDate);
        AppendLe32(localHeader, crc);
        AppendLe32(localHeader, size);                 // compressed size
        AppendLe32(localHeader, size);                 // uncompressed size
        AppendLe16(localHeader, static_cast<unsigned short>(nameUtf8.size()));
        AppendLe16(localHeader, 0);                    // extra field length
        localHeader += nameUtf8;

        out.write(localHeader.data(), static_cast<std::streamsize>(localHeader.size()));
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) {
            if (errorText) {
                *errorText = L"Failed writing to the ZIP archive.";
            }
            return false;
        }

        currentOffset += static_cast<unsigned int>(localHeader.size()) + size;
        central.push_back(record);
        data.clear();
        data.shrink_to_fit();
    }

    const unsigned int centralStartOffset = currentOffset;
    for (const CentralRecord& record : central) {
        std::string header;
        AppendLe32(header, 0x02014b50u);               // central directory signature
        AppendLe16(header, 20);                        // version made by
        AppendLe16(header, 20);                        // version needed to extract
        AppendLe16(header, record.flags);
        AppendLe16(header, 0);                         // method: stored
        AppendLe16(header, dosTime);
        AppendLe16(header, dosDate);
        AppendLe32(header, record.crc);
        AppendLe32(header, record.size);               // compressed size
        AppendLe32(header, record.size);               // uncompressed size
        AppendLe16(header, static_cast<unsigned short>(record.name.size()));
        AppendLe16(header, 0);                         // extra field length
        AppendLe16(header, 0);                         // comment length
        AppendLe16(header, 0);                         // disk number start
        AppendLe16(header, 0);                         // internal attributes
        AppendLe32(header, 0);                         // external attributes
        AppendLe32(header, record.offset);             // relative offset of local header
        header += record.name;
        out.write(header.data(), static_cast<std::streamsize>(header.size()));
        currentOffset += static_cast<unsigned int>(header.size());
    }
    const unsigned int centralSize = currentOffset - centralStartOffset;

    std::string eocd;
    AppendLe32(eocd, 0x06054b50u);                     // end of central directory
    AppendLe16(eocd, 0);                               // disk number
    AppendLe16(eocd, 0);                               // disk with central directory
    AppendLe16(eocd, static_cast<unsigned short>(central.size()));
    AppendLe16(eocd, static_cast<unsigned short>(central.size()));
    AppendLe32(eocd, centralSize);
    AppendLe32(eocd, centralStartOffset);
    AppendLe16(eocd, 0);                               // comment length
    out.write(eocd.data(), static_cast<std::streamsize>(eocd.size()));

    out.close();
    if (!out) {
        if (errorText) {
            *errorText = L"Failed flushing the ZIP archive to disk.";
        }
        return false;
    }
    return true;
}

namespace {

unsigned short ReadLe16(const std::vector<unsigned char>& blob, std::size_t offset) {
    if (offset + 2 > blob.size()) {
        return 0;
    }
    return static_cast<unsigned short>(blob[offset]) |
           static_cast<unsigned short>(static_cast<unsigned short>(blob[offset + 1]) << 8);
}

unsigned int ReadLe32(const std::vector<unsigned char>& blob, std::size_t offset) {
    if (offset + 4 > blob.size()) {
        return 0;
    }
    return static_cast<unsigned int>(blob[offset]) |
           (static_cast<unsigned int>(blob[offset + 1]) << 8) |
           (static_cast<unsigned int>(blob[offset + 2]) << 16) |
           (static_cast<unsigned int>(blob[offset + 3]) << 24);
}

} // namespace

bool MergeZipArchives(const std::vector<std::pair<std::wstring, std::wstring>>& sources,
                      const std::wstring& zipPath,
                      std::wstring* errorText) {
    struct MergedRecord {
        std::string name;
        std::vector<unsigned char> data;
        unsigned int crc = 0;
        unsigned int size = 0;
        unsigned int offset = 0;
        unsigned short flags = 0;
        unsigned short method = 0;
        unsigned short dosTime = 0;
        unsigned short dosDate = 0;
    };

    std::vector<MergedRecord> records;
    for (const auto& source : sources) {
        std::ifstream in(source.first, std::ios::binary);
        if (!in) {
            if (errorText) {
                *errorText = L"Unable to read the source ZIP archive: " + source.first;
            }
            return false;
        }
        std::vector<unsigned char> blob((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
        in.close();
        // Locate the end-of-central-directory record (signature 0x06054b50)
        // scanning backwards from the tail — the comment is normally empty.
        std::size_t eocd = std::size_t(-1);
        if (blob.size() >= 22) {
            for (std::size_t i = blob.size() - 22 + 1; i-- > 0;) {
                if (ReadLe32(blob, i) == 0x06054b50u) {
                    eocd = i;
                    break;
                }
            }
        }
        if (eocd == std::size_t(-1)) {
            if (errorText) {
                *errorText = L"Source ZIP archive has no central directory: " + source.first;
            }
            return false;
        }
        const unsigned short entryCount = ReadLe16(blob, eocd + 10);
        const unsigned int directoryOffset = ReadLe32(blob, eocd + 16);

        std::size_t cursor = directoryOffset;
        for (unsigned short n = 0; n < entryCount; ++n) {
            if (cursor + 46 > blob.size() || ReadLe32(blob, cursor) != 0x02014b50u) {
                if (errorText) {
                    *errorText = L"Corrupt central directory in: " + source.first;
                }
                return false;
            }
            MergedRecord record;
            record.flags = ReadLe16(blob, cursor + 8);
            record.method = ReadLe16(blob, cursor + 10);
            record.dosTime = ReadLe16(blob, cursor + 12);
            record.dosDate = ReadLe16(blob, cursor + 14);
            record.crc = ReadLe32(blob, cursor + 16);
            record.size = ReadLe32(blob, cursor + 20);
            const unsigned int uncompressedSize = ReadLe32(blob, cursor + 24);
            const unsigned short nameLength = ReadLe16(blob, cursor + 28);
            const unsigned short extraLength = ReadLe16(blob, cursor + 30);
            const unsigned short commentLength = ReadLe16(blob, cursor + 32);
            const unsigned int localOffset = ReadLe32(blob, cursor + 42);
            const std::string entryName(reinterpret_cast<const char*>(blob.data()) + cursor + 46, nameLength);
            cursor += 46u + nameLength + extraLength + commentLength;

            // Raw compressed bytes start after the local header's own
            // name/extra lengths (which may differ from the central copy).
            if (localOffset + 30 > blob.size()) {
                if (errorText) {
                    *errorText = L"Corrupt local header in: " + source.first;
                }
                return false;
            }
            const unsigned short localNameLength = ReadLe16(blob, localOffset + 26);
            const unsigned short localExtraLength = ReadLe16(blob, localOffset + 28);
            const std::size_t dataStart = localOffset + 30u + localNameLength + localExtraLength;
            if (dataStart + record.size > blob.size()) {
                if (errorText) {
                    *errorText = L"Truncated entry data in: " + source.first;
                }
                return false;
            }
            record.data.assign(blob.begin() + static_cast<std::ptrdiff_t>(dataStart),
                               blob.begin() + static_cast<std::ptrdiff_t>(dataStart + record.size));
            (void)uncompressedSize;

            const std::string prefixUtf8 = WideToUtf8(source.second);
            std::string newName = prefixUtf8 + entryName;
            const bool nonAscii = std::any_of(newName.begin(), newName.end(),
                                              [](unsigned char c) { return c >= 0x80; });
            if (nonAscii) {
                record.flags |= 0x0800u; // bit 11: UTF-8 name
            }
            record.name = std::move(newName);
            records.push_back(std::move(record));
        }
    }

    std::ofstream out(zipPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (errorText) {
            *errorText = L"Unable to create the merged ZIP archive file.";
        }
        return false;
    }

    unsigned int currentOffset = 0;
    for (MergedRecord& record : records) {
        record.offset = currentOffset;
        std::string localHeader;
        AppendLe32(localHeader, 0x04034b50u);          // local file header signature
        AppendLe16(localHeader, 20);                   // version needed to extract
        AppendLe16(localHeader, record.flags);
        AppendLe16(localHeader, record.method);
        AppendLe16(localHeader, record.dosTime);
        AppendLe16(localHeader, record.dosDate);
        AppendLe32(localHeader, record.crc);
        AppendLe32(localHeader, record.size);          // compressed size
        AppendLe32(localHeader, record.size);          // uncompressed size (stored)
        AppendLe16(localHeader, static_cast<unsigned short>(record.name.size()));
        AppendLe16(localHeader, 0);                    // extra field length
        localHeader += record.name;

        out.write(localHeader.data(), static_cast<std::streamsize>(localHeader.size()));
        out.write(reinterpret_cast<const char*>(record.data.data()),
                  static_cast<std::streamsize>(record.data.size()));
        if (!out) {
            if (errorText) {
                *errorText = L"Failed writing to the merged ZIP archive.";
            }
            return false;
        }
        currentOffset += static_cast<unsigned int>(localHeader.size()) + record.size;
    }

    const unsigned int centralStartOffset = currentOffset;
    for (const MergedRecord& record : records) {
        std::string header;
        AppendLe32(header, 0x02014b50u);               // central directory signature
        AppendLe16(header, 20);                        // version made by
        AppendLe16(header, 20);                        // version needed to extract
        AppendLe16(header, record.flags);
        AppendLe16(header, record.method);
        AppendLe16(header, record.dosTime);
        AppendLe16(header, record.dosDate);
        AppendLe32(header, record.crc);
        AppendLe32(header, record.size);               // compressed size
        AppendLe32(header, record.size);               // uncompressed size
        AppendLe16(header, static_cast<unsigned short>(record.name.size()));
        AppendLe16(header, 0);                         // extra field length
        AppendLe16(header, 0);                         // comment length
        AppendLe16(header, 0);                         // disk number start
        AppendLe16(header, 0);                         // internal attributes
        AppendLe32(header, 0);                         // external attributes
        AppendLe32(header, record.offset);
        header += record.name;
        out.write(header.data(), static_cast<std::streamsize>(header.size()));
        currentOffset += static_cast<unsigned int>(header.size());
    }
    const unsigned int centralSize = currentOffset - centralStartOffset;

    std::string eocd;
    AppendLe32(eocd, 0x06054b50u);                     // end of central directory
    AppendLe16(eocd, 0);                               // disk number
    AppendLe16(eocd, 0);                               // disk with central directory
    AppendLe16(eocd, static_cast<unsigned short>(records.size()));
    AppendLe16(eocd, static_cast<unsigned short>(records.size()));
    AppendLe32(eocd, centralSize);
    AppendLe32(eocd, centralStartOffset);
    AppendLe16(eocd, 0);                               // comment length
    out.write(eocd.data(), static_cast<std::streamsize>(eocd.size()));

    out.close();
    if (!out) {
        if (errorText) {
            *errorText = L"Failed flushing the merged ZIP archive to disk.";
        }
        return false;
    }
    return true;
}

std::wstring ReadUtf8File(const std::wstring& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        return std::wstring();
    }

    std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF && static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF) {
        data.erase(0, 3);
    }
    return Utf8ToWide(data);
}

bool WriteUtf8File(const std::wstring& path, const std::string& content, bool withBom) {
    const std::size_t sep = path.find_last_of(L"\\/");
    if (sep != std::wstring::npos) {
        EnsureDirectory(path.substr(0, sep));
    }

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        return false;
    }

    if (withBom) {
        const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
        output.write(reinterpret_cast<const char*>(bom), 3);
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    return output.good();
}

std::wstring CurrentTimestamp() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t buffer[64] = {};
    swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u:%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buffer;
}

std::wstring FormatErrorMessage(DWORD errorCode) {
    LPWSTR messageBuffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = ::FormatMessageW(flags, nullptr, errorCode, 0, reinterpret_cast<LPWSTR>(&messageBuffer), 0, nullptr);
    if (length == 0 || messageBuffer == nullptr) {
        return FormatString(L"error=%lu", errorCode);
    }

    std::wstring message(messageBuffer, length);
    ::LocalFree(messageBuffer);
    return Trim(message);
}

std::wstring FormatLastErrorMessage() {
    return FormatErrorMessage(::GetLastError());
}

std::wstring FormatString(const wchar_t* format, ...) {
    wchar_t buffer[2048] = {};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
    va_end(args);
    return buffer;
}

bool RunHiddenProcess(const std::wstring& commandLine, DWORD* exitCode, std::wstring* capturedStdout) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    const bool capture = capturedStdout != nullptr;
    if (capture) {
        if (!::CreatePipe(&readPipe, &writePipe, &sa, 0)) {
            return false;
        }
        ::SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (capture) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = writePipe;
        si.hStdError = writePipe;
    }

    PROCESS_INFORMATION pi{};
    std::wstring mutableCommandLine = commandLine;
    const BOOL created = ::CreateProcessW(
        nullptr,
        &mutableCommandLine[0],
        nullptr,
        nullptr,
        capture ? TRUE : FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    if (capture && writePipe) {
        ::CloseHandle(writePipe);
        writePipe = nullptr;
    }

    if (!created) {
        if (readPipe) {
            ::CloseHandle(readPipe);
        }
        return false;
    }

    std::string stdoutBuffer;
    if (capture && readPipe) {
        char temp[4096] = {};
        DWORD bytesRead = 0;
        while (::ReadFile(readPipe, temp, sizeof(temp), &bytesRead, nullptr) && bytesRead > 0) {
            stdoutBuffer.append(temp, temp + bytesRead);
        }
        ::CloseHandle(readPipe);
        readPipe = nullptr;
    }

    ::WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    if (exitCode) {
        *exitCode = code;
    }

    if (capturedStdout) {
        *capturedStdout = Utf8ToWide(stdoutBuffer);
        if (capturedStdout->empty()) {
            const int wideLength = ::MultiByteToWideChar(CP_ACP, 0, stdoutBuffer.c_str(), static_cast<int>(stdoutBuffer.size()), nullptr, 0);
            if (wideLength > 0) {
                std::wstring fallback(static_cast<std::size_t>(wideLength), L'\0');
                ::MultiByteToWideChar(CP_ACP, 0, stdoutBuffer.c_str(), static_cast<int>(stdoutBuffer.size()), &fallback[0], wideLength);
                *capturedStdout = fallback;
            }
        }
    }

    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
}

bool RunPowerShellScript(const std::wstring& script, DWORD* exitCode, std::wstring* capturedStdout) {
    wchar_t tempPath[MAX_PATH] = {};
    if (::GetTempPathW(_countof(tempPath), tempPath) == 0) {
        return false;
    }

    wchar_t tempFile[MAX_PATH] = {};
    if (::GetTempFileNameW(tempPath, L"psc", 0, tempFile) == 0) {
        return false;
    }

    const std::wstring scriptPath = std::wstring(tempFile) + L".ps1";
    ::MoveFileExW(tempFile, scriptPath.c_str(), MOVEFILE_REPLACE_EXISTING);

    if (!WriteUtf8File(scriptPath, WideToUtf8(script), true)) {
        ::DeleteFileW(scriptPath.c_str());
        return false;
    }

    const std::wstring command = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + scriptPath + L"\"";
    const bool result = RunHiddenProcess(command, exitCode, capturedStdout);
    ::DeleteFileW(scriptPath.c_str());
    return result;
}

bool IsRunningAsAdmin() {
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    PSID adminGroup = nullptr;
    BOOL isMember = FALSE;

    if (!::AllocateAndInitializeSid(&authority,
                                    2,
                                    SECURITY_BUILTIN_DOMAIN_RID,
                                    DOMAIN_ALIAS_RID_ADMINS,
                                    0, 0, 0, 0, 0, 0,
                                    &adminGroup)) {
        return false;
    }

    const BOOL ok = ::CheckTokenMembership(nullptr, adminGroup, &isMember);
    ::FreeSid(adminGroup);
    return ok != FALSE && isMember != FALSE;
}

std::wstring GetEnvVar(const wchar_t* name) {
    const DWORD size = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) {
        return std::wstring();
    }
    std::wstring value(static_cast<std::size_t>(size), L'\0');
    ::GetEnvironmentVariableW(name, &value[0], size);
    if (!value.empty() && value.back() == L'\0') {
        value.pop_back();
    }
    return value;
}

std::wstring GetActiveComputerNameShort() {
    wchar_t buffer[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD size = _countof(buffer);
    if (::GetComputerNameW(buffer, &size)) {
        return buffer;
    }
    return L"localhost";
}

std::wstring GetComputerNameShort() {
    // Windows Settings displays the DNS hostname, which can differ from the
    // NetBIOS name when a rename only updated one of the two stores (e.g. a
    // partial rename leaves the DNS name new but the NetBIOS name old).
    // Prefer the DNS hostname so the web page and the installer scripts show
    // exactly the name the user sees in Settings — and the name DNS resolves.
    wchar_t buffer[256] = {};
    DWORD size = static_cast<DWORD>(_countof(buffer));
    if (::GetComputerNameExW(ComputerNamePhysicalDnsHostname, buffer, &size) &&
        buffer[0] != L'\0') {
        return buffer;
    }
    // Next: the configured (pending) NetBIOS name from the registry — what a
    // rename writes before the reboot that activates it.
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                        L"SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ComputerName",
                        0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t netbios[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD valueSize = sizeof(netbios);
        DWORD type = 0;
        const LSTATUS status = ::RegQueryValueExW(key, L"ComputerName", nullptr, &type,
                                                  reinterpret_cast<LPBYTE>(netbios), &valueSize);
        ::RegCloseKey(key);
        if ((status == ERROR_SUCCESS) &&
            (type == REG_SZ || type == REG_EXPAND_SZ) &&
            netbios[0] != L'\0') {
            return netbios;
        }
    }
    return GetActiveComputerNameShort();
}

std::wstring GetLocalIPv4Address() {
    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock != INVALID_SOCKET) {
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(80);
        ::InetPtonA(AF_INET, "8.8.8.8", &remote.sin_addr);

        if (::connect(sock, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0) {
            sockaddr_in local{};
            int localSize = sizeof(local);
            if (::getsockname(sock, reinterpret_cast<sockaddr*>(&local), &localSize) == 0) {
                wchar_t addressBuffer[64] = {};
                if (::InetNtopW(AF_INET, &local.sin_addr, addressBuffer, _countof(addressBuffer)) != nullptr) {
                    ::closesocket(sock);
                    return addressBuffer;
                }
            }
        }
        ::closesocket(sock);
    }

    ULONG family = AF_INET;
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 0;
    ::GetAdaptersAddresses(family, flags, nullptr, nullptr, &size);
    std::vector<unsigned char> buffer(size);
    IP_ADAPTER_ADDRESSES* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    if (::GetAdaptersAddresses(family, flags, nullptr, addresses, &size) == NO_ERROR) {
        for (IP_ADAPTER_ADDRESSES* adapter = addresses; adapter != nullptr; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp) {
                continue;
            }
            if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                continue;
            }

            for (IP_ADAPTER_UNICAST_ADDRESS* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
                if (unicast->Address.lpSockaddr && unicast->Address.lpSockaddr->sa_family == AF_INET) {
                    wchar_t addressBuffer[64] = {};
                    DWORD bufferLength = _countof(addressBuffer);
                    if (::WSAAddressToStringW(unicast->Address.lpSockaddr,
                                              static_cast<DWORD>(unicast->Address.iSockaddrLength),
                                              nullptr,
                                              addressBuffer,
                                              &bufferLength) == 0) {
                        const std::wstring candidate = addressBuffer;
                        if (candidate.rfind(L"169.254.", 0) != 0 && candidate.rfind(L"127.", 0) != 0) {
                            return candidate;
                        }
                    }
                }
            }
        }
    }

    return L"127.0.0.1";
}

bool OpenUrlInBrowser(const std::wstring& url) {
    HINSTANCE result = ::ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

std::wstring QuoteForPowerShell(const std::wstring& value) {
    std::wstring escaped = ReplaceAll(value, L"'", L"''");
    return L"'" + escaped + L"'";
}
