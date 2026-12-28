/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file QoreZipFile.h QoreZipFile class header */
/*
    Qore zip module

    Copyright (C) 2026 Qore Technologies, s.r.o.

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the "Software"),
    to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense,
    and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.
*/

#ifndef _QORE_ZIP_QOREZIPFILE_H
#define _QORE_ZIP_QOREZIPFILE_H

#include "ZipLimits.h"

#include <string>
#include <sys/stat.h>
#include <atomic>
#include <cassert>
#include <map>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <sstream>

//! Default memory stream grow size (128KB)
#define ZIP_MEM_STREAM_GROW_SIZE (128 * 1024)

struct ZipExtractItem;
struct ZipExtractPlan;
struct ZipLinkWay;
class QoreSandboxManagerHelper;

// Open modes
enum ZipMode {
    ZIP_MODE_READ = 0,
    ZIP_MODE_WRITE = 1,
    ZIP_MODE_APPEND = 2,
    ZIP_MODE_MEMORY = 3
};

//! What diff() must know of an entry beside its ZipEntryInfo hash
struct ZipStoredEntry {
    //! the position in the central directory
    int64_t position = 0;
    //! false for AES entries of version 2
    bool has_checksum = true;
};

//! Reads the content of the current entry of a reader and checks it at its end
/** Every method that gives out or copies content uses this class. An entry whose end was not reached is not checked.

    A minizip reader has one position and one open entry. With an archive, the object that has the entry open is entered
    in "user"; when another call takes the reader (see QoreZipFile::takeReader()), the object has lost its place, and
    does not touch the reader any more. All calls must be made with the lock of the archive held.
*/
class ZipEntryReader {
public:
    /** @param reader the minizip reader
        @param has_password if the reader has a password: without one an encrypted entry is not opened, as minizip gives
        out its encrypted data as the content then
        @param user where the archive has the object that has the entry open; nullptr for a reader that nobody else uses
    */
    DLLLOCAL ZipEntryReader(void* reader, bool has_password, ZipEntryReader** user)
        : reader(reader), user(user), has_password(has_password) {
    }

    ZipEntryReader(const ZipEntryReader&) = delete;
    ZipEntryReader& operator=(const ZipEntryReader&) = delete;

    DLLLOCAL ~ZipEntryReader() {
        close();
    }

    //! Opens the entry; returns a minizip error code
    DLLLOCAL int32_t open();

    //! Reads the next bytes
    /** @return the number of bytes, 0 at the end if the size and the checksum are right, or a minizip error code: @c
        MZ_CRC_ERROR if they are not

        Must not be called when lost() returns true
    */
    DLLLOCAL int32_t read(void* buf, int32_t len);

    //! Returns true if the entry was open, and another call has taken the reader since then
    DLLLOCAL bool lost() const {
        return is_open && user && *user != this;
    }

    //! Closes the entry if it is still open; nothing is checked
    DLLLOCAL int32_t close();

    //! Returns true if all bytes that the entry should have were read; the content is not checked yet
    DLLLOCAL bool complete() const {
        return count >= size;
    }

private:
    void* reader;
    ZipEntryReader** user;
    int64_t size = 0;
    int64_t count = 0;
    uint32_t crc = 0;
    uint32_t sum = 0;
    bool has_password;
    bool has_crc = false;
    bool is_open = false;
    bool ended = false;
};

class QoreZipFile;

//! The stream of minizip that the writer of an archive in memory writes to; it writes no more than the limits allow
struct ZipMemoryWriter {
    //! minizip gets the object as a pointer to this member, so it is the first one
    mz_stream stream;
    const QoreZipFile* zip = nullptr;
    //! the stream with the data
    void* memory = nullptr;
    //! the size that the archive would have if it is more than the limit; nothing is written after that
    int64 needed = 0;

    DLLLOCAL ZipMemoryWriter();

    //! Returns the size of the archive
    DLLLOCAL int64 getSize() const;

private:
    DLLLOCAL static void* get(void* ptr) {
        return static_cast<ZipMemoryWriter*>(ptr)->memory;
    }

    DLLLOCAL static int32_t write(void* ptr, const void* buf, int32_t size);
};

//! The stream of minizip that the writer of an archive file writes to: minizip's stream for a file cannot be cut
/** It has a buffer of its own, not that of a FILE: what a full disk did not take stays in the buffer of a FILE, which
    then can neither be written nor dropped.
*/
struct ZipFileWriter {
    //! minizip gets the object as a pointer to this member, so it is the first one
    mz_stream stream;
    //! what the file is
    dev_t dev = 0;
    ino_t ino = 0;
    //! nothing more can be written
    bool failed = false;

    DLLLOCAL ZipFileWriter();

    ZipFileWriter(const ZipFileWriter&) = delete;
    ZipFileWriter& operator=(const ZipFileWriter&) = delete;

    DLLLOCAL ~ZipFileWriter() {
        close(this);
    }

    //! Ends the file at a position, and goes there; returns 0 for OK
    /** What the buffer has after the position is dropped, and what it has before is written to the shorter file
    */
    DLLLOCAL int cut(int64 size);

    DLLLOCAL int64 tell() const {
        return pos;
    }

    //! Writes the content of the buffer; it stays there if that fails, so that it can be written again after cut()
    DLLLOCAL int flush();

private:
    int fd = -1;
    //! the position, and the size of the file with the content of the buffer
    int64 pos = 0;
    int64 end = 0;
    //! what is not written yet, and its place in the file
    std::vector<char> buffer;
    int64 start = 0;

    DLLLOCAL static ZipFileWriter& get(void* ptr) {
        return *static_cast<ZipFileWriter*>(ptr);
    }

    //! Writes data to a position of the file; returns 0 for OK
    DLLLOCAL int writeAt(const char* data, size_t size, int64 offset);

    DLLLOCAL static int32_t open(void* ptr, const char* path, int32_t mode);
    DLLLOCAL static int32_t read(void* ptr, void* buf, int32_t size);
    DLLLOCAL static int32_t write(void* ptr, const void* buf, int32_t size);
    DLLLOCAL static int32_t seek(void* ptr, int64_t offset, int32_t origin);
    DLLLOCAL static int32_t close(void* ptr);
};

//! Where the end of a new archive is before a call writes to it
struct ZipWritePosition {
    int64 data = -1;
    int64 directory = -1;
    uint64_t entries = 0;
};

//! QoreZipFile - private data class for ZipFile Qore class
/** This class is thread-safe: all public methods acquire the lock. Every method that moves the reader or reads from it
    takes the write lock, as there is one reader with one position, and calls takeReader() before; so do the streams for
    each read(). No code of the user runs with the lock held: it is released during the callback of an extraction.

    A stream object (ZipInputStream, ZipOutputStream) is not thread-safe and can be used only from a single thread, but
    streams of one archive can be used in different threads. Only one ZipInputStream can be read at a time: it loses its
    place when another method moves the reader.
*/
class QoreZipFile : public AbstractPrivateData {
    friend struct ZipLinkWay;
    friend class ZipInputStream;
public:
    //! Returns true if an error of an entry can come from a wrong password
    DLLLOCAL static bool isPasswordError(int32_t err, bool encrypted) {
        return err == MZ_PASSWORD_ERROR
            || (encrypted && (err == MZ_CRC_ERROR || err == MZ_DATA_ERROR || err == MZ_BUF_ERROR));
    }

    //! Constructor for file-based archive
    DLLLOCAL QoreZipFile(const char* path, ZipMode mode, const ZipLimitValues& limits, ExceptionSink* xsink,
                         bool recover = false);

    //! Constructor for in-memory archive (from binary data)
    DLLLOCAL QoreZipFile(const BinaryNode* data, const ZipLimitValues& limits, ExceptionSink* xsink,
                         bool recover = false);

    //! Constructor for new in-memory archive
    DLLLOCAL QoreZipFile(const ZipLimitValues& limits, ExceptionSink* xsink);

    //! Increment the active stream count
    DLLLOCAL void refStream() { ++active_streams; }

    //! Decrement the active stream count
    /** Must be called exactly once for each call to refStream(); the stream must not use the archive's minizip handles
        after this call, as another thread can close the archive.
    */
    DLLLOCAL void derefStream() {
        [[maybe_unused]] int previous = active_streams--;
        assert(previous > 0);
    }

    //! Check if there are active streams
    DLLLOCAL bool hasActiveStreams() const { return active_streams > 0; }

    //! Checks if an archive in memory can have more data; an archive in a file always can
    /** @param size the size of the data

        @return 0 for OK, -1 for an exception
    */
    DLLLOCAL int checkMemory(size_t size, ExceptionSink* xsink);

    //! Returns the limits for each call
    DLLLOCAL ZipLimitValues getLimits() const {
        AutoLocker al(limits_lock);
        return limits;
    }

    //! Sets the limits for later calls; raises an exception if restricted code raises one
    DLLLOCAL void setLimits(const ZipLimitValues& values, ExceptionSink* xsink) {
        AutoLocker al(limits_lock);
        if (!values.checkRaised(limits, xsink)) {
            limits = values;
        }
    }

    //! Destructor
    DLLLOCAL virtual ~QoreZipFile();

    //! Close the archive
    DLLLOCAL void close(ExceptionSink* xsink);

    //! Get archive as binary data (for in-memory archives)
    DLLLOCAL BinaryNode* toData(ExceptionSink* xsink);

    //! Get list of all entries
    DLLLOCAL QoreListNode* entries(ExceptionSink* xsink);

    //! Get number of entries
    DLLLOCAL int64 count(ExceptionSink* xsink);

    //! Check if entry exists
    DLLLOCAL bool hasEntry(const char* name, ExceptionSink* xsink);

    //! Read entry as binary data
    DLLLOCAL BinaryNode* read(const char* name, ExceptionSink* xsink);

    //! Reads all files or those with the given names in one pass
    /** @return a hash of the contents by name; the first entry of a name counts
    */
    DLLLOCAL QoreHashNode* readAll(const QoreListNode* names, ExceptionSink* xsink);

    //! Read entry as text
    DLLLOCAL QoreStringNode* readText(const char* name, const char* encoding, ExceptionSink* xsink);

    //! Get entry info
    DLLLOCAL QoreHashNode* getEntry(const char* name, ExceptionSink* xsink);

    //! Add binary data as entry
    DLLLOCAL void add(const char* name, const BinaryNode* data, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Add text as entry
    DLLLOCAL void addText(const char* name, const QoreStringNode* text, const char* encoding,
                          const QoreHashNode* opts, ExceptionSink* xsink);

    //! Add file from filesystem
    DLLLOCAL void addFile(const char* name, const char* filepath, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Add directory entry
    DLLLOCAL void addDirectory(const char* name, ExceptionSink* xsink);

    //! Add symlink entry
    DLLLOCAL void addSymlink(const char* name, const char* target, ExceptionSink* xsink);

    //! Verify archive integrity by reading all entries and checking CRC
    DLLLOCAL QoreListNode* verify(const QoreHashNode* opts, ExceptionSink* xsink);

    //! Extract all entries to directory
    /** Returns a ZipExtractResult hash with the names actually extracted and any entries that were
        skipped because they already existed and overwrite was false.
    */
    DLLLOCAL QoreHashNode* extractAll(const char* destPath, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Extract specific entries to directory; returns list of extracted file paths
    DLLLOCAL QoreListNode* extractEntries(const char* destPath, const QoreListNode* entryNames,
                                          const QoreHashNode* opts, ExceptionSink* xsink);

    //! Extract single entry
    DLLLOCAL void extractEntry(const char* name, const char* destPath, ExceptionSink* xsink);

    //! Add a filesystem path (file or directory) recursively to the archive
    DLLLOCAL void addPath(const char* path, const char* root_path, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Delete entry (not supported)
    DLLLOCAL void deleteEntry(const char* name, ExceptionSink* xsink);

    //! Replace or delete entries in an archive (static — operates on closed archive files)
    /** the new content of an encrypted entry is encrypted with the password in the same way as the entry was
    */
    DLLLOCAL static QoreHashNode* replaceEntries(const char* archive_path, const QoreHashNode* replacements,
                                                  const QoreListNode* delete_names, const char* pwd,
                                                  const ZipLimitValues& limits, ExceptionSink* xsink);

    //! Gets what diff() must know of an entry by its number
    /** @param entry the number of the entry in the archive
        @param stored the data of all entries; they are read with the first call, so that each entry is found at once
        @param rv the data of the entry

        @return false if an exception was raised
    */
    DLLLOCAL bool getStoredEntry(size_t entry, std::vector<ZipStoredEntry>& stored, ZipStoredEntry& rv,
                                 ZipCounter& counter, ExceptionSink* xsink);

    //! Compares the stored data of two entries, without decryption; returns true if they are the same
    /** @param name the name of the entries, for messages
    */
    DLLLOCAL static bool sameStoredData(QoreZipFile& zip1, int64_t position1, QoreZipFile& zip2, int64_t position2,
                                        const char* name, ZipCounter& counter, ExceptionSink* xsink);

    //! Compare two archives and return differences
    DLLLOCAL static QoreHashNode* diff(const char* archive1, const char* archive2, const ZipLimitValues& limits,
                                        ExceptionSink* xsink);

    //! Re-compress an archive with a different compression method
    /** encryption_method follows the same semantics as in ZipAddOptions: -1 = unset (defaults to PKWARE
        when pwd is supplied), ZIP_EM_NONE disables encryption, ZIP_EM_TRAD_PKWARE picks PKWARE explicitly,
        ZIP_EM_AES_{128,192,256} requests AES.
    */
    DLLLOCAL static QoreHashNode* recompress(const char* archive_path, int16_t compression_method,
                                              int16_t compression_level, const char* pwd,
                                              int encryption_method, const ZipLimitValues& limits, ExceptionSink* xsink);

    //! Set password for reading encrypted entries
    DLLLOCAL void setPassword(const char* pwd);

    //! Get archive path
    DLLLOCAL QoreStringNode* getPath() const;

    //! Get archive comment
    DLLLOCAL QoreStringNode* getComment(ExceptionSink* xsink);

    //! Set archive comment
    DLLLOCAL void setComment(const char* comment, ExceptionSink* xsink);

    //! Open an input stream for reading an entry
    DLLLOCAL QoreObject* openInputStream(const char* name, ExceptionSink* xsink);

    //! Open an output stream for writing an entry
    DLLLOCAL QoreObject* openOutputStream(const char* name, const QoreHashNode* opts, ExceptionSink* xsink);

private:
    //! Raises an exception if an archive in memory has reached its limit; returns false if not
    DLLLOCAL bool raiseMemory(ExceptionSink* xsink) const;

    //! Raises the exception for an archive whose end cannot be written
    DLLLOCAL void raiseIncomplete(ExceptionSink* xsink) const;

    //! Returns true if a file is the archive that is written
    DLLLOCAL bool isArchive(const struct stat& st) const {
        return !in_memory && st.st_dev == file_writer.dev && st.st_ino == file_writer.ino;
    }

    //! Closes and deletes the writer and its file
    /** @return a minizip error code: the archive is not complete if it is not MZ_OK
    */
    DLLLOCAL int32_t closeWriter();

    //! The writer writes to this stream
    DLLLOCAL void* getOutput() {
        return in_memory ? static_cast<void*>(&memory_writer) : split_stream;
    }

    //! Takes back all that was written to a new archive after a position; sets incomplete if it cannot
    DLLLOCAL void goBack(const ZipWritePosition& pos);

    //! Takes back what a call has written unless it was successful
    /** An entry that was begun would be a valid one with a part of its content when the archive is closed
    */
    class WriteGuard {
    public:
        DLLLOCAL explicit WriteGuard(QoreZipFile& zip);

        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;

        DLLLOCAL ~WriteGuard() {
            if (!done) {
                zip.goBack(pos);
            }
            // the writer only has a pointer to the password of the call
            applyEncryption(zip.writer, std::string(), ZIP_EM_NONE, nullptr);
        }

        //! The call was successful: writes what is still in the buffer to the archive file, or raises an exception
        /** So the call that finds no room on the disk is the one that is taken back, and not a later one
        */
        DLLLOCAL void keep(ExceptionSink* xsink);

    private:
        QoreZipFile& zip;
        ZipWritePosition pos;
        bool done = false;
    };

    mutable QoreRWLock rwlock;          //!< Read-write lock for thread safety
    std::string filepath;
    ZipMode mode;
    void* reader;                        //!< mz_zip_reader handle
    void* writer;                        //!< mz_zip_writer handle
    void* mem_stream;                    //!< memory stream for in-memory archives
    ZipFileWriter file_writer;           //!< what the writer of an archive file writes to
    void* split_stream = nullptr;        //!< minizip's stream for archives in several parts, on file_writer
    bool incomplete = false;             //!< a call failed, and what it had written could not be taken back
    ZipMemoryWriter memory_writer;       //!< what the writer of an in-memory archive writes to
    std::string password;
    std::string archive_comment;         //!< Archive comment storage for minizip writer lifetime
    bool in_memory;
    bool closed;
    bool recover;                    //!< Recovery mode for corrupted archives
    ZipEntryReader* reader_user = nullptr;  //!< Who has the entry of the reader open, if it is open
    int callbacks = 0;                   //!< Count of extractions that run a callback, with the lock released
    std::atomic<int> active_streams;     //!< Count of streams that are not finished
    int64 archive_size = 0;              //!< Size of the archive that is read, in bytes
    ZipLimitValues limits;               //!< Limits for each call
    //! For the limits only: a callback can set them while the archive is locked
    mutable QoreThreadLock limits_lock;
    // minizip's zero-copy reader borrows the buffer until it is closed. Holding a
    // reference also makes Qore copy-on-write protect it from caller mutations.
    SimpleRefHolder<BinaryNode> source_data;

    //! Goes to the first entry with the given name
    /** @return 0 if it was found, 1 if not, -1 for an exception
    */
    DLLLOCAL int locate(const char* name, ZipCounter& counter, ExceptionSink* xsink);

    //! Goes to the first entry with the given name, and raises an exception if there is none
    /** @return the information of the entry, or nullptr for an exception
    */
    DLLLOCAL mz_zip_file* locateEx(const char* name, ZipCounter& counter, ExceptionSink* xsink);

    //! Returns the list for entries() (must be called with the lock held)
    DLLLOCAL QoreListNode* listEntries(ZipCounter& counter, ExceptionSink* xsink);

    //! Create ZipEntryInfo hash from minizip file info
    DLLLOCAL QoreHashNode* createEntryInfo(mz_zip_file* file_info, ExceptionSink* xsink);

    //! Parse add options
    DLLLOCAL void parseAddOptions(const QoreHashNode* opts, int16_t& compression_method, int16_t& compression_level,
                                  std::string& entry_password, std::string& comment, int64& modified_time,
                                  int& encryption_method, ExceptionSink* xsink);

    //! Apply password and encryption method to a writer
    /** Centralizes the logic for setting password + AES/PKWARE state on the writer and, when using AES,
        populating aes_version / aes_strength in the mz_zip_file header. If file_info is nullptr,
        only writer-level state is set (for stream-style APIs).

        Default encryption when a password is supplied and no explicit method is given is PKWARE
        (ZipCrypto) for maximum interoperability — notably, Windows Explorer's built-in ZIP handler
        does not support WinZip AES encryption.
    */
    DLLLOCAL static void applyEncryption(void* writer, const std::string& pwd, int encryption_method,
                                          mz_zip_file* file_info);

    //! Raise ZIP-PASSWORD-ERROR if any of the listed entries is encrypted but password is empty
    /** When names is nullptr, scans the entire archive. Rewinds the reader on completion so
        subsequent iteration starts fresh.
    */
    DLLLOCAL bool checkPasswordAvailableUnlocked(const std::string& pwd, const QoreListNode* names,
                                                  ZipCounter& counter, ExceptionSink* xsink);

    //! Translate a minizip-ng error code into a Qore exception, picking a user-friendly err class
    /** Maps MZ_PASSWORD_ERROR / MZ_CRC_ERROR on encrypted archives to ZIP-PASSWORD-ERROR
        ("wrong password"); everything else becomes ZIP-ERROR with the raw error number so
        operators can still look it up. \a context is the human-readable operation ("extract",
        "verify entry", …). \a entry_name may be nullptr when no specific entry applies.
    */
    DLLLOCAL static void raiseMzError(ExceptionSink* xsink, int32_t err, const char* context,
                                       const char* entry_name, const char* destPath,
                                       bool entry_encrypted);

    //! Must be called with the write lock held before the reader is moved: a stream that is reading loses its place
    DLLLOCAL void takeReader();

    //! Sets the password of the reader: the given one, or that of the archive if it is empty
    /** The reader keeps the pointer only
    */
    DLLLOCAL void setReaderPassword(const std::string& pwd);

    //! Checks that no stream and no extraction needs the archive (must be called with the write lock held)
    /** @return 0 for OK, -1 for an exception
    */
    DLLLOCAL int checkUnused(const char* what, ExceptionSink* xsink);

    //! Check archive is open and in correct mode (must be called with lock held)
    DLLLOCAL bool checkOpenUnlocked(ExceptionSink* xsink, bool forWrite = false);

    //! Open for reading
    DLLLOCAL void openRead(ExceptionSink* xsink);

    //! Open for writing
    DLLLOCAL void openWrite(ExceptionSink* xsink);

    //! Checks the name of an entry: a relative path that does not lead up
    /** @return 0 for OK, -1 for an exception
    */
    DLLLOCAL static int checkEntryName(const std::string& name, ExceptionSink* xsink);

    //! Returns the components of a path without empty ones and "."
    DLLLOCAL static std::vector<std::string> splitPath(const std::string& path);

    //! Check if the current reader entry is a symlink
    DLLLOCAL bool isSymlinkEntry();

    //! Get the symlink target for the current entry (from linkname or entry data)
    DLLLOCAL std::string getSymlinkTarget(bool has_password, ZipCounter& counter, ExceptionSink* xsink);

    //! Add binary data as entry (must be called with write lock held)
    DLLLOCAL void addUnlocked(const char* name, const BinaryNode* data, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Parse extract options from QoreHashNode
    DLLLOCAL void parseExtractOptions(const QoreHashNode* opts, ZipExtractPlan& plan);

    //! Extracts entries: all are checked before the first one is written
    /** Must be called with the write lock held; it is released while the callback runs

        @param plan the destination and the options
        @param names the names for the check of passwords
        @param name_set the names of the entries to extract; nullptr: all
        @param smh the file-system policy of the caller, if any
        @param extracted the paths of the files and links made
        @param skipped the paths of the entries skipped, as there is a file already; can be nullptr
        @param counter counts what is read
        @param xsink for exceptions

        @return 0 for OK, -1 for an exception
    */
    DLLLOCAL int extractIntern(ZipExtractPlan& plan, const QoreListNode* names,
                               const std::unordered_set<std::string>* name_set, QoreSandboxManagerHelper& smh,
                               QoreListNode* extracted, QoreListNode* skipped, ZipCounter& counter,
                               ExceptionSink* xsink);

    //! Reads the list of the entries to extract, and checks each name
    DLLLOCAL int planEntries(ZipExtractPlan& plan, const std::unordered_set<std::string>* name_set,
                             ZipCounter& counter, ExceptionSink* xsink);

    //! Finds the place of each entry, and checks that they are below the destination and fit together
    DLLLOCAL int planPlaces(ZipExtractPlan& plan, QoreSandboxManagerHelper& smh, ExceptionSink* xsink);

    //! Returns the real directory, below the destination, of a directory of an entry
    DLLLOCAL int planDirectory(ZipExtractPlan& plan, const std::string& name, const std::vector<std::string>& comps,
                               size_t count, std::string& real, ExceptionSink* xsink);

    //! Returns the checked content of the current entry of a reader
    /** The caller counts the memory for it

        @param reader the minizip reader
        @param user see ZipEntryReader
        @param what what is done, for messages
    */
    DLLLOCAL static BinaryNode* readContent(void* reader, bool has_password, ZipEntryReader** user, const char* what,
                                            ZipCounter& counter,
                                            ExceptionSink* xsink);

    //! Checks that the target of a link is below the destination
    DLLLOCAL int checkLinkTarget(const ZipExtractPlan& plan, const ZipExtractItem& item, ExceptionSink* xsink);

    //! Follows the target of a link name by name, through the links of the archive and those that are there already
    /** @return 0 if every way stays below the destination, 1 if one leads outside, -1 for an exception
    */
    DLLLOCAL static int followLink(const ZipExtractPlan& plan, const ZipExtractItem& item, ExceptionSink* xsink);

    //! Makes an entry in its open directory
    /** It is made under another name and gets its own when it is complete; what is there already stays until then

        @return 1 if it was made, 0 if it was skipped, -1 for an exception
    */
    DLLLOCAL int writeItem(const ZipExtractPlan& plan, const ZipExtractItem& item, int dirfd, const char* leaf,
                           ZipCounter& counter, ExceptionSink* xsink);

    //! Goes to an entry of the plan
    DLLLOCAL int32_t gotoItem(const ZipExtractItem& item);
};

//! QoreZipEntry - private data class for ZipEntry Qore class
class QoreZipEntry : public AbstractPrivateData {
public:
    DLLLOCAL QoreZipEntry(const std::string& name, int64 size, int64 compressed_size,
                          int64 modified, int64 crc32, int compression_method,
                          bool is_dir, bool is_encrypted, const std::string& comment);

    DLLLOCAL virtual ~QoreZipEntry();

    DLLLOCAL QoreStringNode* getName() const;
    DLLLOCAL int64 getSize() const { return size; }
    DLLLOCAL int64 getCompressedSize() const { return compressed_size; }
    DLLLOCAL DateTimeNode* getModified() const;
    DLLLOCAL int64 getCrc32() const { return crc32; }
    DLLLOCAL int getCompressionMethod() const { return compression_method; }
    DLLLOCAL bool isDirectory() const { return is_dir; }
    DLLLOCAL bool isEncrypted() const { return is_encrypted; }
    DLLLOCAL QoreStringNode* getComment() const;

private:
    std::string name;
    int64 size;
    int64 compressed_size;
    int64 modified;
    int64 crc32;
    int compression_method;
    bool is_dir;
    bool is_encrypted;
    std::string comment;
};

#endif // _QORE_ZIP_QOREZIPFILE_H
