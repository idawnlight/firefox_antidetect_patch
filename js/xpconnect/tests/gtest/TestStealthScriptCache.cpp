/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <string.h>

#include "crc32c.h"
#include "gtest/gtest.h"
#include "js/Transcoding.h"
#include "mozilla/EndianUtils.h"
#include "mozilla/IOBuffers.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/ScriptPreloader.h"
#include "mozilla/Services.h"
#include "mozilla/ipc/FileDescriptor.h"
#include "mozilla/loader/AutoMemMap.h"
#include "nsDirectoryServiceDefs.h"
#include "nsDirectoryServiceUtils.h"
#include "nsIFile.h"
#include "nsIMemoryReporter.h"
#include "nsIObserverService.h"
#include "nsIThread.h"
#include "nsThreadUtils.h"
#include "prio.h"

namespace mozilla {

struct StealthScriptCacheTestPeer {
  static already_AddRefed<ScriptPreloader> Create(loader::AutoMemMap* aMap) {
    RefPtr<ScriptPreloader> preloader = new ScriptPreloader(aMap);
    return preloader.forget();
  }

  static void RemoveObservers(ScriptPreloader* aPreloader) {
    nsCOMPtr<nsIObserverService> obs = services::GetObserverService();
    if (!obs) {
      return;
    }
    obs->RemoveObserver(aPreloader, "browser-delayed-startup-finished");
    obs->RemoveObserver(aPreloader, "browser-idle-startup-tasks-finished");
    obs->RemoveObserver(aPreloader, "xpcom-shutdown");
    obs->RemoveObserver(aPreloader, "startupcache-invalidate");
  }

  static void SeedHeapEntry(ScriptPreloader* aPreloader, const nsCString& aURL,
                            const nsCString& aCachePath,
                            const nsTArray<uint8_t>& aBytes) {
    nsTArray<uint8_t> copy;
    copy.AppendElements(aBytes);
    aPreloader->NoteStencil(aURL, aCachePath, loader::ProcessType::Parent,
                            std::move(copy), TimeStamp::Now());
    auto* entry = aPreloader->mScripts.Get(aCachePath);
    MOZ_RELEASE_ASSERT(entry);
    entry->mReadyToExecute = true;
  }

  static void AdoptOnCurrentThread(ScriptPreloader* aPreloader,
                                   nsIFile* aFile) {
    aPreloader->StealthAdoptWrittenCache(aFile);
  }

  static void CommitOnMainThread(ScriptPreloader* aPreloader) {
    aPreloader->StealthCommitWrittenCache();
  }

  static bool HasStaged(ScriptPreloader* aPreloader) {
    MonitorAutoLock mal(aPreloader->mMonitor);
    return aPreloader->mStealthStagedWrittenCache != nullptr;
  }

  static loader::AutoMemMap* WrittenMap(ScriptPreloader* aPreloader) {
    return aPreloader->mStealthWrittenCacheData;
  }

  static bool EntryIsMemMapped(ScriptPreloader* aPreloader,
                               const nsCString& aCachePath) {
    auto* entry = aPreloader->mScripts.Get(aCachePath);
    return entry && entry->IsMemMapped();
  }

  static bool EntryHasArray(ScriptPreloader* aPreloader,
                            const nsCString& aCachePath) {
    auto* entry = aPreloader->mScripts.Get(aCachePath);
    return entry && entry->HasArray();
  }

  static const uint8_t* EntryRangeBegin(ScriptPreloader* aPreloader,
                                        const nsCString& aCachePath,
                                        size_t* aLength) {
    auto* entry = aPreloader->mScripts.Get(aCachePath);
    if (!entry || !entry->HasRange()) {
      *aLength = 0;
      return nullptr;
    }
    *aLength = entry->Range().length();
    return entry->Range().begin().get();
  }

  static size_t WrittenCacheCount() {
    return ScriptPreloader::gStealthWrittenCacheData
               ? ScriptPreloader::gStealthWrittenCacheData->Length()
               : 0;
  }

  static bool HasSingletons() {
    return ScriptPreloader::gScriptPreloader ||
           ScriptPreloader::gChildScriptPreloader;
  }

  static void PopLastWrittenCache() {
    if (ScriptPreloader::gStealthWrittenCacheData &&
        !ScriptPreloader::gStealthWrittenCacheData->IsEmpty()) {
      ScriptPreloader::gStealthWrittenCacheData->RemoveLastElement();
    }
  }
};

namespace {

class RecordingMemoryCallback final : public nsIHandleReportCallback {
 public:
  NS_DECL_ISUPPORTS
  NS_IMETHOD Callback(const nsACString& aProcess, const nsACString& aPath,
                      int32_t aKind, int32_t aUnits, int64_t aAmount,
                      const nsACString& aDescription,
                      nsISupports* aData) override {
    if (aPath.EqualsLiteral(
            "explicit/script-preloader/non-heap/memmapped-written-cache")) {
      mWrittenCacheBytes = aAmount;
      mSawWrittenCache = true;
    }
    return NS_OK;
  }
  bool mSawWrittenCache = false;
  int64_t mWrittenCacheBytes = -1;

 private:
  ~RecordingMemoryCallback() = default;
};
NS_IMPL_ISUPPORTS(RecordingMemoryCallback, nsIHandleReportCallback)

nsresult MakeTempFile(const char* aLeaf, nsIFile** aOut) {
  nsCOMPtr<nsIFile> file;
  nsresult rv = NS_GetSpecialDirectory(NS_OS_TEMP_DIR, getter_AddRefs(file));
  if (NS_FAILED(rv)) {
    return rv;
  }
  rv = file->AppendNative(nsDependentCString(aLeaf));
  if (NS_FAILED(rv)) {
    return rv;
  }
  rv = file->CreateUnique(nsIFile::NORMAL_FILE_TYPE, 0600);
  if (NS_FAILED(rv)) {
    return rv;
  }
  file.forget(aOut);
  return NS_OK;
}

nsresult WriteValidCacheFile(nsIFile* aFile, const nsCString& aURL,
                             const nsCString& aCachePath,
                             const nsTArray<uint8_t>& aPayload) {
  static const uint8_t kMagic[] = "mozXDRcachev003";

  loader::OutputBuffer buf;
  buf.codeString(aURL);
  buf.codeString(aCachePath);
  buf.codeUint32(0);
  buf.codeUint32(aPayload.Length());
  EnumSet<loader::ProcessType> processTypes(loader::ProcessType::Parent);
  buf.codeUint8(processTypes);

  uint8_t headerSize[4];
  LittleEndian::writeUint32(headerSize, buf.cursor());
  uint8_t crc[4];
  LittleEndian::writeUint32(crc, ComputeCrc32c(~0, buf.Get(), buf.cursor()));

  AutoFDClose fd;
  nsresult rv = aFile->OpenNSPRFileDesc(PR_WRONLY | PR_TRUNCATE, 0600,
                                        getter_Transfers(fd));
  if (NS_FAILED(rv)) {
    return rv;
  }
  auto writeExact = [&](const void* aData, int32_t aLen) -> bool {
    return PR_Write(fd.get(), aData, aLen) == aLen;
  };
  if (!writeExact(kMagic, sizeof(kMagic)) ||
      !writeExact(headerSize, sizeof(headerSize)) ||
      !writeExact(crc, sizeof(crc)) ||
      !writeExact(buf.Get(), static_cast<int32_t>(buf.cursor()))) {
    return NS_ERROR_FAILURE;
  }
  size_t written = sizeof(kMagic) + sizeof(headerSize) + sizeof(crc) +
                   buf.cursor();
  size_t padding = JS::AlignTranscodingBytecodeOffset(written) - written;
  static const uint8_t kPad[8] = {0};
  if (padding && !writeExact(kPad, static_cast<int32_t>(padding))) {
    return NS_ERROR_FAILURE;
  }
  if (!writeExact(aPayload.Elements(),
                  static_cast<int32_t>(aPayload.Length()))) {
    return NS_ERROR_FAILURE;
  }
  return NS_OK;
}

}  // namespace

TEST(StealthScriptCache, WorkerStagesWithoutMutatingAndMainThreadCommitsWithPostDestroyLifetime)
{
  const nsCString kURL("resource://gre/modules/test-stealth-script-cache.mjs"_ns);
  const nsCString kPath("/resource/gre/modules/test-stealth-script-cache.mjs"_ns);
  nsTArray<uint8_t> payload;
  payload.SetLength(64);
  for (uint32_t i = 0; i < payload.Length(); ++i) {
    payload[i] = static_cast<uint8_t>((i * 13 + 7) & 0xff);
  }

  nsCOMPtr<nsIFile> cacheFile;
  ASSERT_EQ(MakeTempFile("stealth-script-cache.bin", getter_AddRefs(cacheFile)),
            NS_OK);
  auto removeFile = MakeScopeExit([&] { (void)cacheFile->Remove(false); });
  ASSERT_EQ(WriteValidCacheFile(cacheFile, kURL, kPath, payload), NS_OK);

  const size_t priorWrittenCount =
      StealthScriptCacheTestPeer::WrittenCacheCount();

  loader::AutoMemMap initialMap;
  RefPtr<ScriptPreloader> preloader =
      StealthScriptCacheTestPeer::Create(&initialMap);
  ASSERT_TRUE(preloader);
  StealthScriptCacheTestPeer::SeedHeapEntry(preloader, kURL, kPath, payload);

  ASSERT_FALSE(StealthScriptCacheTestPeer::EntryIsMemMapped(preloader, kPath));
  ASSERT_TRUE(StealthScriptCacheTestPeer::EntryHasArray(preloader, kPath));
  size_t heapLen = 0;
  const uint8_t* heapPtr =
      StealthScriptCacheTestPeer::EntryRangeBegin(preloader, kPath, &heapLen);
  ASSERT_TRUE(heapPtr);
  ASSERT_EQ(heapLen, payload.Length());

  // Stage on a background worker thread (mirroring mSaveThread::WriteCache).
  nsCOMPtr<nsIThread> worker;
  ASSERT_EQ(NS_NewNamedThread("TestScriptAdopt", getter_AddRefs(worker)), NS_OK);
  nsCOMPtr<nsIRunnable> adoptTask = NS_NewRunnableFunction(
      "TestStealthAdoptWrittenCache", [preloader, cacheFile]() {
        StealthScriptCacheTestPeer::AdoptOnCurrentThread(preloader, cacheFile);
      });
  ASSERT_EQ(worker->Dispatch(adoptTask.forget(), NS_DISPATCH_NORMAL), NS_OK);
  ASSERT_EQ(worker->Shutdown(), NS_OK);

  // Worker must have staged the mapping WITHOUT touching mScripts or any
  // shared AutoMemMap member.
  EXPECT_TRUE(StealthScriptCacheTestPeer::HasStaged(preloader));
  EXPECT_EQ(StealthScriptCacheTestPeer::WrittenMap(preloader), nullptr);
  EXPECT_EQ(StealthScriptCacheTestPeer::WrittenCacheCount(), priorWrittenCount);
  EXPECT_FALSE(StealthScriptCacheTestPeer::EntryIsMemMapped(preloader, kPath));
  EXPECT_TRUE(StealthScriptCacheTestPeer::EntryHasArray(preloader, kPath));
  size_t afterWorkerLen = 0;
  EXPECT_EQ(StealthScriptCacheTestPeer::EntryRangeBegin(preloader, kPath,
                                                        &afterWorkerLen),
            heapPtr);
  EXPECT_EQ(afterWorkerLen, payload.Length());

  // Commit strictly on the main thread (mirroring CacheWriteComplete).
  StealthScriptCacheTestPeer::CommitOnMainThread(preloader);

  EXPECT_FALSE(StealthScriptCacheTestPeer::HasStaged(preloader));
  loader::AutoMemMap* adoptedMap =
      StealthScriptCacheTestPeer::WrittenMap(preloader);
  ASSERT_NE(adoptedMap, nullptr);
  EXPECT_TRUE(adoptedMap->initialized());
  EXPECT_EQ(StealthScriptCacheTestPeer::WrittenCacheCount(),
            priorWrittenCount + 1);
  EXPECT_TRUE(StealthScriptCacheTestPeer::EntryIsMemMapped(preloader, kPath));
  EXPECT_FALSE(StealthScriptCacheTestPeer::EntryHasArray(preloader, kPath));

  size_t mappedLen = 0;
  const uint8_t* mappedPtr =
      StealthScriptCacheTestPeer::EntryRangeBegin(preloader, kPath, &mappedLen);
  ASSERT_NE(mappedPtr, nullptr);
  EXPECT_NE(mappedPtr, heapPtr);
  ASSERT_EQ(mappedLen, payload.Length());
  EXPECT_EQ(memcmp(mappedPtr, payload.Elements(), payload.Length()), 0);

  // CollectReports must safely lock mMonitor and report the adopted mapping.
  RefPtr<RecordingMemoryCallback> cb = new RecordingMemoryCallback();
  EXPECT_EQ(preloader->CollectReports(cb, nullptr, false), NS_OK);
  EXPECT_TRUE(cb->mSawWrittenCache);
  EXPECT_EQ(static_cast<uint64_t>(cb->mWrittenCacheBytes), adoptedMap->size());

  // Destroy ScriptPreloader (mirroring DeleteSingleton()): the adopted mmap
  // MUST remain alive and readable until DeleteCacheDataSingleton().
  StealthScriptCacheTestPeer::RemoveObservers(preloader);
  preloader = nullptr;

  EXPECT_EQ(StealthScriptCacheTestPeer::WrittenCacheCount(),
            priorWrittenCount + 1);
  EXPECT_TRUE(adoptedMap->initialized());
  EXPECT_EQ(memcmp(mappedPtr, payload.Elements(), payload.Length()), 0);

  // Cleanup static storage.
  if (!StealthScriptCacheTestPeer::HasSingletons()) {
    ScriptPreloader::DeleteCacheDataSingleton();
    EXPECT_EQ(StealthScriptCacheTestPeer::WrittenCacheCount(), 0u);
  } else {
    StealthScriptCacheTestPeer::PopLastWrittenCache();
    EXPECT_EQ(StealthScriptCacheTestPeer::WrittenCacheCount(),
              priorWrittenCount);
  }
}

TEST(StealthScriptCache, AutoMemMapInitFailureResetsFDForCleanRetry)
{
  nsCOMPtr<nsIFile> dirFile;
  ASSERT_EQ(NS_GetSpecialDirectory(NS_OS_TEMP_DIR, getter_AddRefs(dirFile)),
            NS_OK);

  nsCOMPtr<nsIFile> validFile;
  ASSERT_EQ(MakeTempFile("stealth-valid-map.bin", getter_AddRefs(validFile)),
            NS_OK);
  auto removeValid = MakeScopeExit([&] { (void)validFile->Remove(false); });
  {
    AutoFDClose fd;
    ASSERT_EQ(validFile->OpenNSPRFileDesc(PR_WRONLY | PR_TRUNCATE, 0600,
                                          getter_Transfers(fd)),
              NS_OK);
    static const char kData[] = "stealth-ok";
    ASSERT_EQ(PR_Write(fd.get(), kData, sizeof(kData)),
              static_cast<int32_t>(sizeof(kData)));
  }

  loader::AutoMemMap map;
  // Directory opens FD with PR_RDONLY on Unix, then MemoryMappedFile::Open
  // fails (!S_ISREG). mFD must be closed and nulled.
  EXPECT_TRUE(map.init(dirFile).isErr());
  EXPECT_FALSE(map.initialized());
  EXPECT_FALSE(map.cloneFileDescriptor().IsValid());
  // Retrying init() on a valid file must not leak mFD or hit MOZ_ASSERT(!mFD).
  EXPECT_TRUE(map.init(validFile).isOk());
  EXPECT_TRUE(map.initialized());
  EXPECT_TRUE(map.cloneFileDescriptor().IsValid());
}

}  // namespace mozilla
