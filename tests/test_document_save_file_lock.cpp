// -*- coding: utf-8 -*-
//
// Pipeline f4a82c1e Phase 3 — cumulative single-session save/file-lock mechanism.
//
// WHAT THIS PINS DOWN
// -------------------
// A full-rewrite Document::save() on Windows writes a temp file, drops the
// document's own handle, then remove()s the original and rename()s the temp
// over it (src/core/Document.cpp). That remove() fails while *any other holder*
// keeps the source fz_document alive, because the OS file handle stays open —
// so save() exhausts its retry budget and throws, leaving the on-disk file
// byte-identical to the pre-edit original (a silent lost-changes hazard in a
// long-lived session).
//
// The prior 3e91a7c4 closure doc ("B-1") and a comment on the redaction-save
// path both assert that an in-flight *tile render worker* is such a holder,
// because "display lists keep the document alive via fz_keep_document". These
// tests establish the ground truth empirically:
//
//   * a held display list (exactly what an in-flight TileRenderer worker owns)
//     does NOT keep the source locked — the save succeeds; and
//   * a held Page (fz_load_page → fz_keep_document, e.g. MainWindow's toolPage_
//     / commandPages_) HISTORICALLY kept it locked on Windows — the save threw.
//
// GitHub #477 changed the second half: Document now opens its file through a
// FILE_SHARE_DELETE stream (openDocumentShareDelete, src/core/Document.cpp), so
// a held Page no longer blocks the atomic replace on Windows either. Both
// platforms now share one contract, pinned below for each: a full-rewrite save
// under a held Page SUCCEEDS, genuinely replaces the file at the path, and the
// held Page keeps reading the superseded bytes it already has open. The
// render-lifetime framing of B-1 stays refuted: tile workers were always safe.

#include <gtest/gtest.h>
#include "core/Document.h"
#include "core/Page.h"
#include "core/MuPdfContext.h"

#include <filesystem>
#include <memory>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  // GitHub #477: file-index + share-delete probes
#else
#include <sys/stat.h>
#endif

namespace {

class DocumentSaveFileLockTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::filesystem::path fixture =
            std::filesystem::path(TEST_FIXTURES_DIR) / "test_3page.pdf";
        if (!std::filesystem::exists(fixture)) {
            GTEST_SKIP() << "test_3page.pdf not available";
        }
        tempPdf = std::filesystem::temp_directory_path() /
                  "pdfe_save_file_lock_f4a82c1e.pdf";
        stageFreshCopy(fixture);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(tempPdf, ec);
    }

    // Reset the working file to a pristine copy of the fixture. Each arm forces
    // the full-rewrite temp+rename path (not the incremental append, which does
    // not remove the open original and so is not exposed to the lock).
    void stageFreshCopy(const std::filesystem::path& fixture) {
        std::error_code ec;
        std::filesystem::remove(tempPdf, ec);
        std::filesystem::copy_file(
            fixture, tempPdf,
            std::filesystem::copy_options::overwrite_existing, ec);
        ASSERT_FALSE(ec) << "failed to stage temp copy: " << ec.message();
    }

    std::filesystem::path fixture() const {
        return std::filesystem::path(TEST_FIXTURES_DIR) / "test_3page.pdf";
    }

    std::filesystem::path tempPdf;
};

// Control: a full-rewrite save with no external holder succeeds.
TEST_F(DocumentSaveFileLockTest, FullRewriteSaveSucceedsWithNoHolder) {
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, tempPdf);
    ASSERT_NE(doc, nullptr);
    doc->markRequiresFullRewrite();

    EXPECT_NO_THROW(doc->save(tempPdf));

    // The rewrite produced a valid, reopenable file.
    auto verifyCtx = std::make_shared<pdfe::core::MuPdfContext>();
    auto reopened = pdfe::core::Document::open(verifyCtx, tempPdf);
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(reopened->pageCount(), 3);
}

// A held display list — exactly what an in-flight TileRenderer worker owns — is
// NOT a file-lock holder. This is the empirical refutation of the "B-1"
// render-lifetime hazard: rendering a tile while a save fires is safe.
TEST_F(DocumentSaveFileLockTest, HeldDisplayListDoesNotLockSave) {
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, tempPdf);
    ASSERT_NE(doc, nullptr);
    doc->markRequiresFullRewrite();

    // Own a display list across the save, mirroring a render worker mid-render.
    void* displayList = doc->createDisplayList(0);
    ASSERT_NE(displayList, nullptr);

    EXPECT_NO_THROW(doc->save(tempPdf))
        << "a held display list must not lock a full-rewrite save "
           "(render workers are save-safe)";

    // "Did not throw" is not "wrote a usable document": re-open the target and
    // confirm the full rewrite really produced a readable 3-page PDF, not a
    // truncated or half-staged one (GitHub #163).
    {
        auto verifyCtx = std::make_shared<pdfe::core::MuPdfContext>();
        auto reopened = pdfe::core::Document::open(verifyCtx, tempPdf);
        ASSERT_NE(reopened, nullptr)
            << "the save that 'succeeded' under a held display list produced a "
               "file that will not re-open";
        EXPECT_EQ(reopened->pageCount(), 3);
    }

    // Drop the display list on the document's context to avoid leaking it.
    doc->context()->execute([displayList](fz_context* c) {
        fz_drop_display_list(c, static_cast<fz_display_list*>(displayList));
    });
}

#ifdef _WIN32
// GitHub #477 — the Windows half of the shared contract. The document's file
// is opened through a FILE_SHARE_DELETE stream (openDocumentShareDelete), so a
// held Page no longer blocks the atomic replace: the save SUCCEEDS, the path
// holds the newly written document (a NEW file, proven by the volume file
// index changing), and the held Page stays usable because it reads the
// superseded file it already has open — the POSIX inode semantics the save
// path was designed around. Before GitHub #477 this test pinned the opposite
// (EXPECT_ANY_THROW): the CRT-opened MuPDF stream had no FILE_SHARE_DELETE,
// so the GUI's File > Save failed "Access is denied" whenever any canvas,
// tool or panel still held a Page.
TEST_F(DocumentSaveFileLockTest, HeldPageLocksFullRewriteSave) {
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, tempPdf);
    ASSERT_NE(doc, nullptr);
    doc->markRequiresFullRewrite();

    // The identity of the file currently at the path (volume + file index —
    // the NTFS analogue of an inode number).
    auto fileIndexAt = [](const std::filesystem::path& p,
                          BY_HANDLE_FILE_INFORMATION& out) -> bool {
        HANDLE h = ::CreateFileW(p.native().c_str(), 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE
                                     | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const bool ok = ::GetFileInformationByHandle(h, &out) != FALSE;
        ::CloseHandle(h);
        return ok;
    };
    BY_HANDLE_FILE_INFORMATION before{};
    ASSERT_TRUE(fileIndexAt(tempPdf, before));

    std::unique_ptr<pdfe::core::Page> page = doc->page(0);
    ASSERT_NE(page, nullptr);

    EXPECT_NO_THROW(doc->save(tempPdf))
        << "with the GitHub #477 share-delete stream a held Page must not "
           "block a full-rewrite save";

    // The save really published a NEW file (not a quiet no-op).
    BY_HANDLE_FILE_INFORMATION after{};
    ASSERT_TRUE(fileIndexAt(tempPdf, after));
    EXPECT_FALSE(after.nFileIndexHigh == before.nFileIndexHigh
                 && after.nFileIndexLow == before.nFileIndexLow)
        << "the full-rewrite save did not replace the file at the path";

    // The held Page still works: it reads the superseded file it kept open.
    EXPECT_FALSE(page->boundingBox().isEmpty())
        << "the Page held across the save no longer reads its document";
    page.reset();

    auto verifyCtx = std::make_shared<pdfe::core::MuPdfContext>();
    auto reopened = pdfe::core::Document::open(verifyCtx, tempPdf);
    ASSERT_NE(reopened, nullptr) << "the saved file does not re-open";
    EXPECT_EQ(reopened->pageCount(), 3);
}

// GitHub #477, the mechanism itself: the handle the open document holds on its
// own file must grant FILE_SHARE_DELETE. Probed directly — an unrelated opener
// asking for DELETE access succeeds only if EVERY existing handle on the file
// shares delete. This catches a regression of the stream-open mode even if a
// save-path workaround were to mask the symptom the test above pins.
TEST_F(DocumentSaveFileLockTest, DocumentOpenGrantsShareDelete) {
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, tempPdf);
    ASSERT_NE(doc, nullptr);

    HANDLE h = ::CreateFileW(tempPdf.native().c_str(), DELETE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE
                                 | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                             nullptr);
    const DWORD err = ::GetLastError();
    EXPECT_NE(h, INVALID_HANDLE_VALUE)
        << "a DELETE-access open of the document's file was refused (Win32 "
           "error " << err << ") — some handle on the open document lacks "
           "FILE_SHARE_DELETE, which is exactly the GitHub #477 defect";
    if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
}
#else
// GitHub #387 -- the POSIX half of the same contract. POSIX has no mandatory
// share modes: an open descriptor does not stop the original from being
// replaced, so a held Page is NOT a save lock here. The full-rewrite save
// publishes a new inode over the path while the Page keeps the old inode
// alive. The user-visible contract both platforms share is "no lost changes
// and no half-written file". On Windows that means refusing; here it means the
// save SUCCEEDS, the path holds the newly written document, and the held Page
// stays usable because it reads the old inode it already has open.
TEST_F(DocumentSaveFileLockTest, HeldPageLocksFullRewriteSave) {
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, tempPdf);
    ASSERT_NE(doc, nullptr);
    doc->markRequiresFullRewrite();

    struct stat before{};
    ASSERT_EQ(::stat(tempPdf.c_str(), &before), 0);

    std::unique_ptr<pdfe::core::Page> page = doc->page(0);
    ASSERT_NE(page, nullptr);

    EXPECT_NO_THROW(doc->save(tempPdf))
        << "on POSIX a held Page cannot block replacing the path, so a "
           "full-rewrite save must succeed rather than report a lock that does "
           "not exist";

    // The save really published a NEW file. Without this, a save that quietly
    // did nothing would pass the reopen check below just as well.
    struct stat after{};
    ASSERT_EQ(::stat(tempPdf.c_str(), &after), 0);
    EXPECT_NE(before.st_ino, after.st_ino)
        << "the full-rewrite save did not replace the file at the path";

    // The held Page still works: it reads the old inode it kept open.
    EXPECT_FALSE(page->boundingBox().isEmpty())
        << "the Page held across the save no longer reads its document";
    page.reset();

    auto verifyCtx = std::make_shared<pdfe::core::MuPdfContext>();
    auto reopened = pdfe::core::Document::open(verifyCtx, tempPdf);
    ASSERT_NE(reopened, nullptr) << "the saved file does not re-open";
    EXPECT_EQ(reopened->pageCount(), 3);
}
#endif

// Dropping the Page before saving removes the only holder, so the save
// succeeds — the remedy the fix for the ordinary save path must achieve.
TEST_F(DocumentSaveFileLockTest, DroppingPageBeforeSaveUnlocksIt) {
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, tempPdf);
    ASSERT_NE(doc, nullptr);
    doc->markRequiresFullRewrite();

    std::unique_ptr<pdfe::core::Page> page = doc->page(0);
    ASSERT_NE(page, nullptr);
    page.reset();  // release the holder — the drain the caller must perform

    EXPECT_NO_THROW(doc->save(tempPdf));

    auto verifyCtx = std::make_shared<pdfe::core::MuPdfContext>();
    auto reopened = pdfe::core::Document::open(verifyCtx, tempPdf);
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(reopened->pageCount(), 3);
}

}  // namespace
