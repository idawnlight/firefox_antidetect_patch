/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// platform/script-cache: after the startup script cache is written, adopt the
// cache file we just wrote in place of the heap copies of the same bytes.
//
// Included ONLY by ScriptPreloader.cpp, as the very last thing in the file,
// after "}  // namespace mozilla". It is not a header and cannot be compiled on
// its own: it needs three things that exist only inside that translation unit,
// namely the file-static MAGIC, the anonymous-namespace gLog and the
// using-directives of the file (mozilla::loader, JS), which it inherits by
// reopening namespace mozilla. LOG is already #undef'd at that point, so
// MOZ_LOG is used directly. It must not be listed in moz.build.
//
// Both functions are members of ScriptPreloader (declared in
// ScriptPreloader.h), so the private state (mScripts, mMonitor,
// mStealthWrittenCacheData, mStealthStagedWrittenCache, and the nested type
// CachedStencil) is reached with no friend declaration and no accessor.
//
// Threading & lifetime invariants:
// 1. StealthAdoptWrittenCache runs on mSaveThread inside WriteCache(). It ONLY
//    maps aCacheFile into a local UniquePtr<AutoMemMap>, validates the header
//    and CRC, parses (mCachePath, mSize, mRange) into a staged object, and
//    stashes it in mStealthStagedWrittenCache under mMonitor. It never touches
//    mScripts or any shared AutoMemMap.
// 2. StealthCommitWrittenCache runs strictly on the main thread inside
//    CacheWriteComplete() (for both parent and mChildCache), mutating mScripts
//    and moving ownership of the adopted AutoMemMap into static
//    gStealthWrittenCacheData.
// 3. gStealthWrittenCacheData is freed in ScriptPreloader::
//    DeleteCacheDataSingleton() (after gComponentManager->Shutdown()), so any
//    borrowed JS::Stencil decoded from the adopted mapping stays valid past
//    ScriptPreloader::DeleteSingleton().

#ifndef StealthScriptCache_inl_h
#define StealthScriptCache_inl_h

#include <inttypes.h>
#include <string.h>

#include "mozilla/UniquePtr.h"

namespace mozilla {

StaticAutoPtr<nsTArray<UniquePtr<AutoMemMap>>>
    ScriptPreloader::gStealthWrittenCacheData;

/* static */
void ScriptPreloader::StealthDeleteWrittenCacheData() {
  gStealthWrittenCacheData = nullptr;
}

void ScriptPreloader::StealthReportWrittenCache(
    nsIHandleReportCallback* aHandleReport, nsISupports* aData) {
  // The mapping of the file written in THIS session, adopted in place of the
  // heap copies (StealthAdoptWrittenCache). It must be reported, otherwise the
  // megabytes vanish from the heap and show up nowhere else, and a total that
  // does not add up is indistinguishable from a real saving.
  AssertIsOnMainThread();
  size_t bytes = mStealthWrittenCacheData
                     ? mStealthWrittenCacheData->nonHeapSizeOfExcludingThis()
                     : 0;
  MOZ_COLLECT_REPORT(
      "explicit/script-preloader/non-heap/memmapped-written-cache",
      KIND_NONHEAP, UNITS_BYTES,
      bytes,
      "The cache file this session wrote, mapped read-only and adopted in "
      "place of the heap copies of the same bytes.");
}

// After writing the cache file, adopt the bytes of the FILE in place of the
// heap copies: map the file just written and repoint every entry inside the
// mapping, freeing the buffers and stencils that become redundant.
//
// Why it exists. With a WARM profile this cache is a file mapping and costs no
// heap: mXDRRange points inside mCacheData, IsMemMapped() is true and
// FreeData() has nothing to free. With a FRESH profile the same bytes are
// anonymous heap, because they were built in memory for the write, and they
// stay there for the whole session: measured 16.52 MB in the parent process,
// unchanged between 40 s and 180 s, with the 13,343,940-byte file already on
// disk. This brings the first session to the same state as the second.
//
// The bytes are on disk: from here on keeping a copy on the heap means having
// the same thing twice. MoveTo updates `cacheFile` to the new location, so it
// is the file to map (the caller, WriteCache, passes it right after MoveTo).
//
// It returns nothing: the only caller (WriteCache) used to log the error and
// carry on, so the logging lives here and the hook is a single line. The text
// of the two log messages is the same as before.
void ScriptPreloader::StealthAdoptWrittenCache(nsIFile* aCacheFile) {
  auto adopt = [&]() -> Result<Ok, nsresult> {
    auto staged = std::make_unique<StealthStagedWrittenCache>();
    staged->mCacheData = std::make_unique<AutoMemMap>();
    MOZ_TRY(staged->mCacheData->init(aCacheFile));

    // Reading the header of the mapped file: the same arithmetic and the same
    // checks as InitCacheInternal, READER side. The WRITER computes the start
    // of the data section as MAGIC + headerSize + header, without the 4 bytes
    // of the crc that it does write, while the READER counts them. The two
    // formulas give the same result only because the alignment is a divisor of
    // 4. This is a copy of InitCacheInternal (which stays as it is in Mozilla):
    // if that one changes, this one must change too.
    auto size = staged->mCacheData->size();

    uint32_t headerSize;
    uint32_t crc;
    if (size < sizeof(MAGIC) + sizeof(headerSize) + sizeof(crc)) {
      return Err(NS_ERROR_UNEXPECTED);
    }

    auto data = staged->mCacheData->get<uint8_t>();
    MOZ_RELEASE_ASSERT(JS::IsTranscodingBytecodeAligned(data.get()));

    auto end = data + size;

    if (memcmp(MAGIC, data.get(), sizeof(MAGIC))) {
      return Err(NS_ERROR_UNEXPECTED);
    }
    data += sizeof(MAGIC);

    headerSize = LittleEndian::readUint32(data.get());
    data += sizeof(headerSize);

    crc = LittleEndian::readUint32(data.get());
    data += sizeof(crc);

    if (data + headerSize > end) {
      return Err(NS_ERROR_UNEXPECTED);
    }

    if (crc != ComputeCrc32c(~0, data.get(), headerSize)) {
      return Err(NS_ERROR_UNEXPECTED);
    }

    Range<const uint8_t> header(data, data + headerSize);
    data += headerSize;

    // Reconstruct alignment padding if required.
    size_t currentOffset = data - staged->mCacheData->get<uint8_t>();
    size_t alignedOffset = JS::AlignTranscodingBytecodeOffset(currentOffset);
    if (alignedOffset > size) {
      return Err(NS_ERROR_UNEXPECTED);
    }
    data += alignedOffset - currentOffset;

    InputBuffer buf(header);

    size_t offset = 0;
    while (!buf.finished()) {
      nsCString url;
      nsCString cachePath;
      uint32_t scriptOffset = 0;
      uint32_t scriptSize = 0;
      EnumSet<ProcessType> processTypes{};
      buf.codeString(url);
      buf.codeString(cachePath);
      buf.codeUint32(scriptOffset);
      buf.codeUint32(scriptSize);
      buf.codeUint8(processTypes);
      if (buf.error()) {
        return Err(NS_ERROR_UNEXPECTED);
      }

      // Make sure offsets match what we'd expect based on script ordering and
      // size, as a basic sanity check.
      if (scriptOffset != offset) {
        return Err(NS_ERROR_UNEXPECTED);
      }
      const size_t remaining = end - data;
      if (scriptOffset > remaining || scriptSize > remaining - scriptOffset) {
        return Err(NS_ERROR_UNEXPECTED);
      }

      auto scriptData = data + scriptOffset;
      if (!JS::IsTranscodingBytecodeAligned(scriptData.get())) {
        return Err(NS_ERROR_UNEXPECTED);
      }
      offset += scriptSize;

      staged->mEntries.AppendElement(StealthStagedWrittenEntry{
          std::move(cachePath), scriptSize,
          JS::TranscodeRange(scriptData, scriptData + scriptSize)});
    }

    if (buf.error()) {
      return Err(NS_ERROR_UNEXPECTED);
    }

    {
      mMonitor.AssertNotCurrentThreadOwns();
      MonitorAutoLock mal(mMonitor);
      mStealthStagedWrittenCache = std::move(staged);
    }
    return Ok();
  };

  // If the adoption fails it is not an error of the WRITE: the file is valid
  // and the session carries on with the previous behaviour, that is, the heap
  // copies. It is logged and we go on, because failing the write for a missed
  // optimization would be worse than the problem it solves.
  if (auto result = adopt(); result.isErr()) {
    MOZ_LOG(gLog, LogLevel::Info,
            ("Could not adopt the written cache (0x%" PRIx32 "), keeping the "
             "heap copies\n",
             static_cast<uint32_t>(result.unwrapErr())));
  }
}

void ScriptPreloader::StealthCommitWrittenCache() {
  AssertIsOnMainThread();

  UniquePtr<StealthStagedWrittenCache> staged;
  {
    mMonitor.AssertNotCurrentThreadOwns();
    MonitorAutoLock mal(mMonitor);
    staged = std::move(mStealthStagedWrittenCache);
  }

  if (!staged || !staged->mCacheData || !staged->mCacheData->initialized()) {
    return;
  }

  mSaveMonitor.NoteOnMainThread();
  // Adopt ONLY ONCE per ScriptPreloader instance, and never after cache
  // invalidation. Existing entries or borrowed stencils may point into the
  // first adopted mapping, which stays alive in gStealthWrittenCacheData until
  // DeleteCacheDataSingleton().
  if (mCacheInvalidated || mStealthWrittenCacheData) {
    return;
  }

  size_t adopted = 0;
  size_t borrowed = 0;

  {
    mMonitor.AssertNotCurrentThreadOwns();
    MonitorAutoLock mal(mMonitor);

    for (const auto& entry : staged->mEntries) {
      auto* live = mScripts.Get(entry.mCachePath);
      if (!live) {
        continue;
      }

      if (!live->mReadyToExecute) {
        continue;
      }

      // A stencil that BORROWS the buffer cannot be left behind: destroying
      // the buffer under it would give dangling pointers, and releasing our
      // reference is not enough, because someone else may hold one. This entry
      // stays as it is.
      if (live->mStencil && JS::StencilIsBorrowed(live->mStencil)) {
        borrowed++;
        continue;
      }

      // The bytes must be the same, not only the key.
      if (live->mSize != entry.mSize) {
        continue;
      }

      // Replace the heap copy with the same bytes taken from the mapped cache
      // file. After this step IsMemMapped() is true, so FreeData() is again
      // the correct no-op and there is nothing left to free: the only copy of
      // the bytes is the file.
      live->mXDRRange.reset();
      if (!live->mXDRData.empty()) {
        live->mXDRData.destroy();
      }
      live->mXDRRange.emplace(entry.mRange);
      live->mStencil = nullptr;
      adopted++;
    }
  }

  if (adopted > 0) {
    if (!gStealthWrittenCacheData) {
      gStealthWrittenCacheData = new nsTArray<UniquePtr<AutoMemMap>>();
    }
    AutoMemMap* raw = staged->mCacheData.get();
    gStealthWrittenCacheData->AppendElement(std::move(staged->mCacheData));
    mStealthWrittenCacheData = raw;
  }

  MOZ_LOG(gLog, LogLevel::Info,
          ("Adopted the written cache: %zu scripts, %zu left borrowed\n",
           adopted, borrowed));
}

}  // namespace mozilla

#endif  // StealthScriptCache_inl_h
