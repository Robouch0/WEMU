#pragma once

#include <string>
#include <cstdint>

// Registers HLE for the Cafe filesystem (FSOpenFile/FSReadFile/...). Guest paths under
// "/vol/content" are served from the host content root set via SetFsContentRoot().
void RegisterFsFunctions();

// Sets the host directory that backs "/vol/content" (typically "<gamedir>/content").
void SetFsContentRoot(const std::string &hostPath);

// Optional read-only add-on content from the matching installed title.
void SetFsAddOnRoot(const std::string &hostPath, std::uint64_t id = 0);
std::uint64_t FsAddOnId();
const std::string &FsAddOnMount();
bool FsHasAddOnEntry(std::uint16_t entry);

// Optional host SD card root. Empty disables SD card emulation.
void SetFsSdRoot(const std::string &hostPath);

// Registers a fallback content root (title-update layering: primary root first, then layers).
void AddFsContentLayer(const std::string &hostPath);

// Resolves a read-only content path using the same update layers as FSOpenFile.
std::string ResolveFsContentPath(const std::string &guestPath);
