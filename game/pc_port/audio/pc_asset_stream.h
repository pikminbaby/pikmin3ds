// Minimal read-only file stream for the audio loaders.
// PC: plain std::ifstream over the extracted "assets/" folder.
// 3DS: the same interface, but served straight out of the GameCube disc image
// through the Dolphin DVD layer, so nothing has to be extracted to the SD card.
#pragma once
#include <fstream>
#include <string>

#ifndef __3DS__
using pc_asset_ifstream = std::ifstream;
#else
#include <cstring>
#include <ios>
#include "Dolphin/dvd.h"

class pc_asset_ifstream {
public:
    pc_asset_ifstream(const std::string& path, std::ios::openmode mode = std::ios::binary)
        : pc_asset_ifstream(path.c_str(), mode) {}
    pc_asset_ifstream(const char* path, std::ios::openmode mode = std::ios::binary) {
        std::memset(&mInfo, 0, sizeof(mInfo));
        if (!path) return;
        // "assets/dataDir/..." on PC is "/dataDir/..." on the disc.
        if (std::strncmp(path, "assets/", 7) == 0) path += 7;
        else if (std::strncmp(path, "./assets/", 9) == 0) path += 9;
        mOpen = DVDOpen(path, &mInfo) != 0;
        mGood = mOpen;
        if (mOpen && (mode & std::ios::ate)) mPos = mInfo.length;
    }
    ~pc_asset_ifstream() { if (mOpen) DVDClose(&mInfo); }
    pc_asset_ifstream(const pc_asset_ifstream&) = delete;
    pc_asset_ifstream& operator=(const pc_asset_ifstream&) = delete;

    explicit operator bool() const { return mGood; }
    bool operator!() const { return !mGood; }
    bool good() const { return mGood; }
    std::streamsize tellg() const { return mGood ? (std::streamsize)mPos : -1; }
    pc_asset_ifstream& seekg(std::streamoff off) {
        if (!mOpen || off < 0 || (u32)off > mInfo.length) mGood = false;
        else mPos = (u32)off;
        return *this;
    }
    pc_asset_ifstream& read(char* dst, std::streamsize n) {
        if (!mGood || n < 0 || !dst) { mGood = false; return *this; }
        if (n == 0) return *this;
        if ((u64)mPos + (u64)n > mInfo.length) { mGood = false; return *this; }
        if (DVDReadPrio(&mInfo, dst, (s32)n, (s32)mPos, 2) != (s32)n) { mGood = false; return *this; }
        mPos += (u32)n;
        return *this;
    }

private:
    DVDFileInfo mInfo;
    u32 mPos = 0;
    bool mOpen = false;
    bool mGood = false;
};
#endif
