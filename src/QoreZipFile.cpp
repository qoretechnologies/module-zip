/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file QoreZipFile.cpp QoreZipFile class implementation */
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

#include "QoreZipFile.h"
#include "GlobPattern.h"
#include "ZipInputStream.h"
#include "ZipOutputStream.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Forward declarations for class IDs
DLLLOCAL extern qore_classid_t CID_ZIPINPUTSTREAM;
DLLLOCAL extern qore_classid_t CID_ZIPOUTPUTSTREAM;
DLLLOCAL extern QoreClass* QC_ZIPINPUTSTREAM;
DLLLOCAL extern QoreClass* QC_ZIPOUTPUTSTREAM;

//! A file descriptor that is closed with the object
class ZipFdHolder {
public:
    DLLLOCAL explicit ZipFdHolder(int fd = -1) : fd(fd) {
    }

    ZipFdHolder(const ZipFdHolder&) = delete;
    ZipFdHolder& operator=(const ZipFdHolder&) = delete;

    DLLLOCAL ~ZipFdHolder() {
        reset();
    }

    DLLLOCAL int get() const {
        return fd;
    }

    //! Closes the descriptor, and takes another one; returns what close() returned
    DLLLOCAL int reset(int nfd = -1) {
        int rc = fd >= 0 ? close(fd) : 0;
        fd = nfd;
        return rc;
    }

    //! Gives the descriptor away
    DLLLOCAL int release() {
        int rv = fd;
        fd = -1;
        return rv;
    }

private:
    int fd;
};

// Constructor for file-based archive
QoreZipFile::QoreZipFile(const char* path, ZipMode m, const ZipLimitValues& limits, ExceptionSink* xsink, bool recover)
    : filepath(path), mode(m), reader(nullptr), writer(nullptr), mem_stream(nullptr),
      in_memory(false), closed(false), recover(recover), active_streams(0), limits(limits) {
    if (mode == ZIP_MODE_READ) {
        openRead(xsink);
    } else {
        openWrite(xsink);
    }
}

//! Raises the exception for an archive that cannot be opened
static void zip_open_error(int32_t err, const char* path, const ZipLimitValues& limits, int64 size,
                           ExceptionSink* xsink) {
    std::string name = path ? std::string("archive '") + path + "'" : "archive from binary data";
    // from patches/minizip-directory-size.patch
    if (err == MZ_CD_SIZE_ERROR) {
        ZipCounter counter(limits, size, "");
        // no limit allows more than minizip can handle
        if (!counter.addMemory(INT64_MAX, nullptr, xsink)) {
            xsink->raiseException("ZIP-ERROR", "failed to open ZIP %s: its directory is too large", name.c_str());
        }
        return;
    }
    xsink->raiseException("ZIP-ERROR", "failed to open ZIP %s%s: error %d", name.c_str(), path ? " for reading" : "",
        err);
}

//! Returns the size of an archive file with all its parts
static int64 zip_file_size(void* reader, const char* path) {
    struct stat st;
    int64 size = stat(path, &st) ? 0 : st.st_size;
    void* zip_handle = nullptr;
    uint32_t disk = 0;
    if (mz_zip_reader_get_zip_handle(reader, &zip_handle) != MZ_OK
        || mz_zip_get_disk_number_with_cd(zip_handle, &disk) != MZ_OK) {
        return size;
    }
    // the other parts of a split archive: archive.z01 and so on, as in minizip's mz_stream_split_open_disk()
    std::string part(path);
    size_t pos = part.rfind('.');
    if (pos == std::string::npos) {
        return size;
    }
    part.erase(pos);
    for (uint32_t i = 1; i <= disk; ++i) {
        char ext[16];
        snprintf(ext, sizeof(ext), ".z%02u", i);
        // the number is the archive's: the first part that is not there is the last one
        if (stat((part + ext).c_str(), &st)) {
            break;
        }
        size += st.st_size;
    }
    return size;
}

//! Opens an archive file with a new reader
/** @param reader the reader; it is deleted in case of an error
    @param size the size of the archive

    @return 0 for OK, -1 for an exception
*/
static int zip_open_file(void*& reader, const char* path, const ZipLimitValues& limits, int64& size,
                         ExceptionSink* xsink) {
    mz_zip_reader_set_max_cd_size(reader, limits.max_memory_size);
    int32_t err = mz_zip_reader_open_file(reader, path);
    if (err != MZ_OK) {
        mz_zip_reader_delete(&reader);
        reader = nullptr;
        zip_open_error(err, path, limits, 0, xsink);
        return -1;
    }
    size = zip_file_size(reader, path);
    return 0;
}

// Constructor for in-memory archive (from binary data)
QoreZipFile::QoreZipFile(const BinaryNode* data, const ZipLimitValues& limits, ExceptionSink* xsink, bool recover)
    : mode(ZIP_MODE_READ), reader(nullptr), writer(nullptr), mem_stream(nullptr),
      in_memory(true), closed(false), recover(recover), active_streams(0),
      archive_size(data->size()), limits(limits), source_data(static_cast<BinaryNode*>(data->refSelf())) {
    // Create memory stream from binary data
    mem_stream = mz_stream_mem_create();
    if (!mem_stream) {
        xsink->raiseException("ZIP-ERROR", "failed to create memory stream");
        return;
    }

    // Open using buffer API
    reader = mz_zip_reader_create();
    if (!reader) {
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
        xsink->raiseException("ZIP-ERROR", "failed to create zip reader");
        return;
    }

    if (recover) {
        mz_zip_reader_set_recover(reader, 1);
    }

    mz_zip_reader_set_max_cd_size(reader, limits.max_memory_size);
    int32_t err = mz_zip_reader_open_buffer(reader, (const uint8_t*)data->getPtr(), data->size(), 0);
    if (err != MZ_OK) {
        mz_zip_reader_delete(&reader);
        reader = nullptr;
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
        zip_open_error(err, nullptr, limits, archive_size, xsink);
    }
}

ZipMemoryWriter::ZipMemoryWriter() {
    static mz_stream_vtbl vtbl = {
        [](void*, const char*, int32_t) -> int32_t { return MZ_OK; },
        [](void* s) -> int32_t { return mz_stream_is_open(get(s)); },
        [](void* s, void* buf, int32_t size) -> int32_t { return mz_stream_read(get(s), buf, size); },
        write,
        [](void* s) -> int64_t { return mz_stream_tell(get(s)); },
        [](void* s, int64_t offset, int32_t origin) -> int32_t { return mz_stream_seek(get(s), offset, origin); },
        [](void*) -> int32_t { return MZ_OK; },
        [](void* s) -> int32_t { return mz_stream_error(get(s)); },
        nullptr,
        nullptr,
        [](void* s, int32_t prop, int64_t* value) -> int32_t { return mz_stream_get_prop_int64(get(s), prop, value); },
        [](void* s, int32_t prop, int64_t value) -> int32_t { return mz_stream_set_prop_int64(get(s), prop, value); },
    };
    stream.vtbl = &vtbl;
    stream.base = nullptr;
}

int32_t ZipMemoryWriter::write(void* ptr, const void* buf, int32_t size) {
    ZipMemoryWriter* self = static_cast<ZipMemoryWriter*>(ptr);
    int64 end = mz_stream_tell(self->memory) + size;
    if (self->needed || end > self->zip->getLimits().max_memory_size) {
        self->needed = std::max(self->needed, end);
        return MZ_WRITE_ERROR;
    }
    return mz_stream_write(self->memory, buf, size);
}

int64 ZipMemoryWriter::getSize() const {
    int32_t size = 0;
    if (memory) {
        mz_stream_mem_get_buffer_length(memory, &size);
    }
    return size;
}

//! The size of the buffer of an archive file
constexpr size_t ZipFileBufferSize = 64 * 1024;

ZipFileWriter::ZipFileWriter() {
    static mz_stream_vtbl vtbl = {
        open,
        [](void* s) -> int32_t { return get(s).fd >= 0 ? MZ_OK : MZ_OPEN_ERROR; },
        read,
        write,
        [](void* s) -> int64_t { return get(s).pos; },
        seek,
        close,
        [](void*) -> int32_t { return errno; },
        nullptr,
        nullptr,
        nullptr,
        nullptr,
    };
    stream.vtbl = &vtbl;
    stream.base = nullptr;
}

int32_t ZipFileWriter::open(void* ptr, const char* path, int32_t mode) {
    ZipFileWriter& self = get(ptr);
    const bool append = mode & MZ_OPEN_MODE_APPEND;
    ZipFdHolder fd(::open(path, O_RDWR | O_CLOEXEC | (append ? 0 : O_CREAT | O_TRUNC), S_IRUSR | S_IWUSR | S_IRGRP));
    struct stat st;
    if (fd.get() < 0 || fstat(fd.get(), &st)) {
        return MZ_OPEN_ERROR;
    }
    self.buffer.reserve(ZipFileBufferSize);
    self.fd = fd.release();
    self.dev = st.st_dev;
    self.ino = st.st_ino;
    self.end = append ? st.st_size : 0;
    self.pos = self.end;
    return MZ_OK;
}

int ZipFileWriter::writeAt(const char* data, size_t size, int64 offset) {
    while (size) {
        ssize_t rc = pwrite(fd, data, size, offset);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc <= 0) {
            if (!rc) {
                errno = EIO;
            }
            return -1;
        }
        data += rc;
        size -= rc;
        offset += rc;
    }
    return 0;
}

int ZipFileWriter::flush() {
    if (!buffer.empty() && writeAt(buffer.data(), buffer.size(), start)) {
        return -1;
    }
    buffer.clear();
    return 0;
}

int32_t ZipFileWriter::read(void* ptr, void* buf, int32_t size) {
    ZipFileWriter& self = get(ptr);
    if (self.flush()) {
        return MZ_READ_ERROR;
    }
    int32_t done = 0;
    while (done < size) {
        ssize_t rc = pread(self.fd, static_cast<char*>(buf) + done, size - done, self.pos);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc < 0) {
            return MZ_READ_ERROR;
        }
        if (!rc) {
            break;
        }
        done += rc;
        self.pos += rc;
    }
    return done;
}

int32_t ZipFileWriter::write(void* ptr, const void* buf, int32_t size) {
    ZipFileWriter& self = get(ptr);
    if (self.failed) {
        return MZ_WRITE_ERROR;
    }
    const char* data = static_cast<const char*>(buf);
    // the buffer has one piece of the file
    if ((self.start + (int64)self.buffer.size() != self.pos || self.buffer.size() + size > ZipFileBufferSize)
        && self.flush()) {
        return MZ_WRITE_ERROR;
    }
    if ((size_t)size > ZipFileBufferSize) {
        if (self.writeAt(data, size, self.pos)) {
            return MZ_WRITE_ERROR;
        }
    } else {
        if (self.buffer.empty()) {
            self.start = self.pos;
        }
        self.buffer.insert(self.buffer.end(), data, data + size);
    }
    self.pos += size;
    self.end = std::max(self.end, self.pos);
    return size;
}

int32_t ZipFileWriter::seek(void* ptr, int64_t offset, int32_t origin) {
    ZipFileWriter& self = get(ptr);
    offset += origin == MZ_SEEK_SET ? 0 : origin == MZ_SEEK_CUR ? self.pos : self.end;
    if (offset < 0) {
        return MZ_SEEK_ERROR;
    }
    self.pos = offset;
    return MZ_OK;
}

int32_t ZipFileWriter::close(void* ptr) {
    ZipFileWriter& self = get(ptr);
    if (self.fd < 0) {
        return MZ_OK;
    }
    int rc = self.flush();
    self.buffer = std::vector<char>();
    if (::close(self.fd)) {
        rc = -1;
    }
    self.fd = -1;
    return rc ? MZ_CLOSE_ERROR : MZ_OK;
}

int ZipFileWriter::cut(int64 size) {
    if (fd < 0) {
        return -1;
    }
    if (start + (int64)buffer.size() > size) {
        buffer.resize(std::max<int64>(size - start, 0));
    }
    int rc;
    do {
        rc = ftruncate(fd, size);
    } while (rc && errno == EINTR);
    if (rc) {
        return rc;
    }
    pos = end = size;
    return flush();
}

QoreZipFile::WriteGuard::WriteGuard(QoreZipFile& zip) : zip(zip) {
    void* handle = nullptr;
    void* directory = nullptr;
    if (mz_zip_writer_get_zip_handle(zip.writer, &handle) == MZ_OK
        && mz_zip_get_cd_mem_stream(handle, &directory) == MZ_OK) {
        pos.data = mz_stream_tell(zip.getOutput());
        pos.directory = mz_stream_tell(directory);
        mz_zip_get_number_entry(handle, &pos.entries);
    }
}

void QoreZipFile::WriteGuard::keep(ExceptionSink* xsink) {
    if (!zip.in_memory && zip.file_writer.flush()) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to write to the archive");
        return;
    }
    done = true;
}

void QoreZipFile::goBack(const ZipWritePosition& pos) {
    void* handle = nullptr;
    void* directory = nullptr;
    if (pos.data < 0 || pos.directory < 0 || mz_zip_writer_get_zip_handle(writer, &handle) != MZ_OK
        || mz_zip_get_cd_mem_stream(handle, &directory) != MZ_OK) {
        incomplete = true;
        return;
    }
    // this also writes the end of the entry, which is taken back with the rest, or cannot be written
    if (mz_zip_entry_is_open(handle) == MZ_OK) {
        mz_zip_entry_close(handle);
    }
    mz_zip_set_number_entry(handle, pos.entries);
    if (mz_stream_seek(directory, pos.directory, MZ_SEEK_SET) != MZ_OK) {
        incomplete = true;
        return;
    }
    mz_stream_mem_set_buffer_limit(directory, (int32_t)pos.directory);
    if (!in_memory) {
        incomplete = file_writer.cut(pos.data);
        return;
    }
    memory_writer.needed = 0;
    if (mz_stream_seek(mem_stream, pos.data, MZ_SEEK_SET) != MZ_OK) {
        incomplete = true;
        return;
    }
    mz_stream_mem_set_buffer_limit(mem_stream, (int32_t)pos.data);
}

void QoreZipFile::raiseIncomplete(ExceptionSink* xsink) const {
    xsink->raiseException("ZIP-ERROR", "the archive is not complete: a call that failed had written a part of an "
        "entry, which could not be taken back");
}

bool QoreZipFile::raiseMemory(ExceptionSink* xsink) const {
    ZipCounter counter(getLimits(), 0, "writing a ZIP archive in memory");
    return memory_writer.needed && counter.addMemory(memory_writer.needed, nullptr, xsink);
}

int QoreZipFile::checkMemory(size_t size, ExceptionSink* xsink) {
    QoreAutoRWReadLocker lock(rwlock);
    if (!in_memory) {
        return 0;
    }
    ZipCounter counter(getLimits(), 0, "writing a ZIP archive in memory");
    return counter.addMemory(memory_writer.getSize(), nullptr, xsink) || counter.addMemory(size, nullptr, xsink)
        ? -1 : 0;
}

// Constructor for new in-memory archive
QoreZipFile::QoreZipFile(const ZipLimitValues& limits, ExceptionSink* xsink)
    : mode(ZIP_MODE_WRITE), reader(nullptr), writer(nullptr), mem_stream(nullptr),
      in_memory(true), closed(false), recover(false), active_streams(0), limits(limits) {
    // Create memory stream for writing
    mem_stream = mz_stream_mem_create();
    if (!mem_stream) {
        xsink->raiseException("ZIP-ERROR", "failed to create memory stream");
        return;
    }

    mz_stream_mem_set_grow_size(mem_stream, ZIP_MEM_STREAM_GROW_SIZE);
    int32_t err = mz_stream_open(mem_stream, nullptr, MZ_OPEN_MODE_CREATE);
    if (err != MZ_OK) {
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
        xsink->raiseException("ZIP-ERROR", "failed to open memory stream: error %d", err);
        return;
    }

    // Create writer on memory stream
    writer = mz_zip_writer_create();
    if (!writer) {
        mz_stream_close(mem_stream);
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
        xsink->raiseException("ZIP-ERROR", "failed to create zip writer");
        return;
    }

    memory_writer.zip = this;
    memory_writer.memory = mem_stream;
    err = mz_zip_writer_open(writer, &memory_writer, 0);
    if (err != MZ_OK) {
        mz_zip_writer_delete(&writer);
        writer = nullptr;
        mz_stream_close(mem_stream);
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
        xsink->raiseException("ZIP-ERROR", "failed to create in-memory ZIP archive: error %d", err);
    }
}

//! Writes an entry of any size
static int32_t zip_write_data(void* writer, const BinaryNode* data, mz_zip_file* file_info, ExceptionSink* xsink) {
    // mz_zip_writer_add_buffer takes a signed 32-bit total length. Keep the
    // entry size intact and let minizip request a chunk at a time instead.
    struct Cursor {
        const char* ptr;
        size_t remaining;
        size_t unchecked;
        ExceptionSink* xsink;
    } cursor{static_cast<const char*>(data->getPtr()), data->size(), 0, xsink};
    auto read_chunk = [](void* stream, void* dest, int32_t size) -> int32_t {
        auto& src = *static_cast<Cursor*>(stream);
        size_t n = std::min<size_t>(src.remaining, size);
        if (n) {
            memcpy(dest, src.ptr, n);
            src.ptr += n;
            src.remaining -= n;
            src.unchecked += n;
            if (src.unchecked >= 1024 * 1024) {
                src.unchecked = 0;
                if (qore_check_cancel(src.xsink, "adding entry to ZIP archive")) {
                    return MZ_INTERNAL_ERROR;
                }
            }
        }
        return static_cast<int32_t>(n);
    };
    return mz_zip_writer_add_info(writer, &cursor, read_chunk, file_info);
}

//! Copies the content of the current entry of a reader to a new entry while it is checked
/** @param counter counts the bytes
    @param err set to the error of the reader, if there was one

    @return the error of the writer; an exception can be raised, too
*/
static int32_t zip_transfer_data(void* writer, ZipEntryReader& entry, mz_zip_file* file_info, ZipCounter& counter,
                                 int32_t& err, ExceptionSink* xsink) {
    struct Source {
        ZipEntryReader& entry;
        const char* name;
        ZipCounter& counter;
        int32_t& err;
        ExceptionSink* xsink;
    } source{entry, file_info->filename, counter, err, xsink};
    auto read_chunk = [](void* stream, void* dest, int32_t size) -> int32_t {
        auto& src = *static_cast<Source*>(stream);
        int32_t rc = src.entry.read(dest, size);
        if (rc < 0) {
            src.err = rc;
        } else if (rc && src.counter.addBytes(rc, src.name, src.xsink)) {
            return MZ_INTERNAL_ERROR;
        }
        return rc;
    };
    return mz_zip_writer_add_info(writer, &source, read_chunk, file_info);
}

//! Copies the current entry of a reader as it is stored
/** As mz_zip_writer_copy_from_reader(), but it can be stopped, and what it copies is counted

    @return a minizip error code; an exception can be raised, too
*/
static int32_t zip_copy_entry(void* writer, void* reader, mz_zip_file* file_info, ZipCounter& counter,
                              ExceptionSink* xsink) {
    void* src = nullptr;
    void* dst = nullptr;
    int32_t err = mz_zip_reader_get_zip_handle(reader, &src);
    if (err == MZ_OK) {
        err = mz_zip_writer_get_zip_handle(writer, &dst);
    }
    if (err == MZ_OK) {
        err = mz_zip_entry_read_open(src, 1, nullptr);
    }
    if (err != MZ_OK) {
        return err;
    }
    ON_BLOCK_EXIT([src, dst]() {
        // after an error
        if (mz_zip_entry_is_open(src) == MZ_OK) {
            mz_zip_entry_close(src);
        }
        if (mz_zip_entry_is_open(dst) == MZ_OK) {
            mz_zip_entry_close(dst);
        }
    });
    err = mz_zip_entry_write_open(dst, file_info, MZ_COMPRESS_LEVEL_DEFAULT, 1, nullptr);
    if (err == MZ_OK && mz_zip_attrib_is_dir(file_info->external_fa, file_info->version_madeby) != MZ_OK) {
        std::vector<char> buf(64 * 1024);
        while ((err = mz_zip_entry_read(src, buf.data(), (int32_t)buf.size())) > 0) {
            if (counter.addBytes(err, file_info->filename, xsink)) {
                return MZ_INTERNAL_ERROR;
            }
            if (mz_zip_entry_write(dst, buf.data(), err) != err) {
                return MZ_WRITE_ERROR;
            }
        }
    }
    uint32_t crc32 = 0;
    int64_t compressed_size = 0;
    int64_t uncompressed_size = 0;
    if (err == MZ_OK) {
        err = mz_zip_entry_read_close(src, &crc32, &compressed_size, &uncompressed_size);
    }
    return err == MZ_OK ? mz_zip_entry_write_close(dst, crc32, compressed_size, uncompressed_size) : err;
}

//! Returns true if an entry has a checksum of its content
/** The content of an AES entry of version 2 has an authentication code only: its checksum field says nothing, whatever
    value it has.
*/
static bool zip_has_checksum(const mz_zip_file* file_info) {
    return !(file_info->flag & MZ_ZIP_FLAG_ENCRYPTED) || file_info->aes_version < 2;
}

//! Returns the encryption method of an entry
static int zip_encryption_method(const mz_zip_file* file_info) {
    if (!(file_info->flag & MZ_ZIP_FLAG_ENCRYPTED)) {
        return ZIP_EM_NONE;
    }
    if (!file_info->aes_version) {
        return ZIP_EM_TRAD_PKWARE;
    }
    switch (file_info->aes_strength) {
        case MZ_AES_STRENGTH_128: return ZIP_EM_AES_128;
        case MZ_AES_STRENGTH_192: return ZIP_EM_AES_192;
        default: return ZIP_EM_AES_256;
    }
}

//! Closes and deletes a writer
/** @return a minizip error code: the archive is not complete if it is not MZ_OK
*/
static int32_t zip_close_writer(void*& writer) {
    int32_t err = mz_zip_writer_close(writer);
    mz_zip_writer_delete(&writer);
    writer = nullptr;
    return err;
}

int32_t QoreZipFile::closeWriter() {
    // an archive that is not complete gets no end, so that nothing takes it for a valid one
    file_writer.failed = incomplete;
    int32_t err = zip_close_writer(writer);
    if (split_stream) {
        // the archive can have been longer before
        if (err == MZ_OK && file_writer.cut(file_writer.tell())) {
            err = MZ_WRITE_ERROR;
        }
        int32_t close_err = mz_stream_split_close(split_stream);
        mz_stream_split_delete(&split_stream);
        if (err == MZ_OK) {
            err = close_err;
        }
    }
    return err;
}

QoreZipFile::~QoreZipFile() {
    ExceptionSink xsink;
    close(&xsink);
}

void QoreZipFile::openRead(ExceptionSink* xsink) {
    // Check filesystem sandbox access
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(filepath.c_str(), QSEC_READ, xsink)) {
        return;
    }

    // Check for interrupt before file I/O
    if (qore_check_cancel(xsink, "opening ZIP archive for reading")) {
        return;
    }

    reader = mz_zip_reader_create();
    if (!reader) {
        xsink->raiseException("ZIP-ERROR", "failed to create zip reader");
        return;
    }

    if (recover) {
        mz_zip_reader_set_recover(reader, 1);
    }

    zip_open_file(reader, filepath.c_str(), limits, archive_size, xsink);
}

void QoreZipFile::openWrite(ExceptionSink* xsink) {
    // Check filesystem sandbox access (need write and create for new files)
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(filepath.c_str(), QSEC_WRITE | QSEC_CREATE, xsink)) {
        return;
    }

    // Check for interrupt before file I/O
    if (qore_check_cancel(xsink, "opening ZIP archive for writing")) {
        return;
    }

    writer = mz_zip_writer_create();
    if (!writer) {
        xsink->raiseException("ZIP-ERROR", "failed to create zip writer");
        return;
    }

    const char* path = filepath.c_str();
    // a file that is not there is made, also its directory
    const bool append = mode == ZIP_MODE_APPEND && mz_os_file_exists(path) == MZ_OK;
    size_t pos = filepath.rfind('/');
    if (pos != std::string::npos && pos) {
        std::string dir = filepath.substr(0, pos);
        if (mz_os_file_exists(dir.c_str()) != MZ_OK) {
            mz_dir_make(dir.c_str());
        }
    }
    // as mz_zip_writer_open_file(), with file_writer in the place of minizip's streams for a file and its buffer
    split_stream = mz_stream_split_create();
    int32_t err = split_stream ? MZ_OK : MZ_MEM_ERROR;
    if (err == MZ_OK) {
        mz_stream_set_base(split_stream, &file_writer);
        err = mz_stream_open(split_stream, path, MZ_OPEN_MODE_READWRITE
            | (append ? MZ_OPEN_MODE_APPEND : MZ_OPEN_MODE_CREATE));
    }
    if (err == MZ_OK) {
        err = mz_zip_writer_open(writer, split_stream, append);
    }
    if (err != MZ_OK) {
        mz_zip_writer_delete(&writer);
        writer = nullptr;
        if (split_stream) {
            mz_stream_split_close(split_stream);
            mz_stream_split_delete(&split_stream);
        }
        xsink->raiseException("ZIP-ERROR", "failed to open ZIP archive '%s' for writing: error %d", path, err);
    }
}

void QoreZipFile::close(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (closed) {
        return;
    }

    if (checkUnused("close", xsink)) {
        return;
    }

    if (reader) {
        mz_zip_reader_close(reader);
        mz_zip_reader_delete(&reader);
        reader = nullptr;
    }

    int32_t err = MZ_OK;
    if (writer) {
        err = closeWriter();
    }

    if (mem_stream) {
        mz_stream_close(mem_stream);
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
    }

    source_data = nullptr;
    closed = true;

    if (incomplete) {
        raiseIncomplete(xsink);
        return;
    }
    // an archive in memory is dropped here, so it does not have to be complete
    if (err != MZ_OK && !memory_writer.needed) {
        xsink->raiseException("ZIP-ERROR", "failed to write the end of the archive: error %d", err);
    }
}

BinaryNode* QoreZipFile::toData(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!in_memory) {
        xsink->raiseException("ZIP-ERROR", "toData() can only be called on in-memory archives");
        return nullptr;
    }

    if (closed) {
        xsink->raiseException("ZIP-ERROR", "archive is already closed");
        return nullptr;
    }

    if (checkUnused("finalize", xsink)) {
        return nullptr;
    }

    if (incomplete) {
        raiseIncomplete(xsink);
        return nullptr;
    }

    // before the end of the archive is written: the archive stays as it is, and can be returned with a higher limit
    ZipCounter counter(getLimits(), 0, "returning ZIP archive data");
    if (counter.addMemory(memory_writer.getSize(), nullptr, xsink)) {
        return nullptr;
    }

    if (writer) {
        // Close the writer first to finalize the archive
        int32_t err = zip_close_writer(writer);
        if (err != MZ_OK || memory_writer.needed) {
            // the archive is not complete, so nothing can be returned later either
            mz_stream_close(mem_stream);
            mz_stream_mem_delete(&mem_stream);
            mem_stream = nullptr;
            closed = true;
            if (!raiseMemory(xsink)) {
                xsink->raiseException("ZIP-ERROR", "failed to write the end of the archive: error %d", err);
            }
            return nullptr;
        }
    }

    // Get the buffer from the memory stream
    const void* buf = nullptr;
    int32_t buf_size = 0;
    mz_stream_mem_get_buffer(mem_stream, &buf);
    mz_stream_mem_get_buffer_length(mem_stream, &buf_size);

    if (!buf || buf_size <= 0) {
        xsink->raiseException("ZIP-ERROR", "failed to get archive data");
        return nullptr;
    }

    // Make a copy of the data
    void* copy = malloc(buf_size);
    if (!copy) {
        xsink->raiseException("ZIP-ERROR", "failed to allocate memory for archive data");
        return nullptr;
    }
    memcpy(copy, buf, buf_size);

    // Clean up memory stream since we're done with it
    if (mem_stream) {
        mz_stream_close(mem_stream);
        mz_stream_mem_delete(&mem_stream);
        mem_stream = nullptr;
    }

    // Mark as closed since we've finalized the archive
    closed = true;

    return new BinaryNode(copy, buf_size);
}

int QoreZipFile::checkUnused(const char* what, ExceptionSink* xsink) {
    if (callbacks) {
        xsink->raiseException("ZIP-ERROR", "cannot %s archive while its entries are extracted", what);
        return -1;
    }
    if (active_streams > 0) {
        xsink->raiseException("ZIP-ERROR", "cannot %s archive with %d active stream(s)", what, (int)active_streams);
        return -1;
    }
    return 0;
}

void QoreZipFile::takeReader() {
    if (reader_user) {
        reader_user = nullptr;
        mz_zip_reader_entry_close(reader);
    }
}

void QoreZipFile::setReaderPassword(const std::string& pwd) {
    const std::string& p = pwd.empty() ? password : pwd;
    mz_zip_reader_set_password(reader, p.empty() ? nullptr : p.c_str());
}

bool QoreZipFile::checkOpenUnlocked(ExceptionSink* xsink, bool forWrite) {
    if (closed) {
        xsink->raiseException("ZIP-ERROR", "archive is closed");
        return false;
    }

    if (forWrite && !writer) {
        xsink->raiseException("ZIP-ERROR", "archive is not open for writing");
        return false;
    }

    if (!forWrite && !reader) {
        xsink->raiseException("ZIP-ERROR", "archive is not open for reading");
        return false;
    }

    if (forWrite && incomplete) {
        raiseIncomplete(xsink);
        return false;
    }
    return true;
}

int QoreZipFile::checkEntryName(const std::string& name, ExceptionSink* xsink) {
    if (name.empty()) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "archive entry without a name");
        return -1;
    }
    if (name.find('\0') != std::string::npos) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "NUL character in archive entry path: '%s'", name.c_str());
        return -1;
    }
    if (name[0] == '/') {
        xsink->raiseException("ZIP-SECURITY-ERROR", "absolute path in archive entry: '%s'", name.c_str());
        return -1;
    }
    // Windows-style paths
    if (name.find('\\') != std::string::npos) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "backslash in archive entry path: '%s'", name.c_str());
        return -1;
    }
    for (const std::string& comp : splitPath(name)) {
        if (comp == "..") {
            xsink->raiseException("ZIP-SECURITY-ERROR", "path traversal detected in archive entry: '%s'",
                name.c_str());
            return -1;
        }
    }
    return 0;
}

std::vector<std::string> QoreZipFile::splitPath(const std::string& path) {
    std::vector<std::string> comps;
    size_t pos = 0;
    while (pos < path.size()) {
        size_t end = path.find('/', pos);
        if (end == std::string::npos) {
            end = path.size();
        }
        if (end > pos && path.compare(pos, end - pos, ".")) {
            comps.push_back(path.substr(pos, end - pos));
        }
        pos = end + 1;
    }
    return comps;
}

bool QoreZipFile::isSymlinkEntry() {
    void* zip_handle = nullptr;
    if (mz_zip_reader_get_zip_handle(reader, &zip_handle) != MZ_OK || !zip_handle) {
        return false;
    }
    return mz_zip_entry_is_symlink(zip_handle) == MZ_OK;
}

std::string QoreZipFile::getSymlinkTarget(bool has_password, ZipCounter& counter, ExceptionSink* xsink) {
    // First check the linkname from the extra field
    mz_zip_file* file_info = nullptr;
    int32_t err = mz_zip_reader_entry_get_info(reader, &file_info);
    if (err != MZ_OK || !file_info) {
        return std::string();
    }

    if (file_info->linkname && file_info->linkname[0] != '\0') {
        return std::string(file_info->linkname);
    }

    // Otherwise, the symlink target is stored as the entry's data content
    if (file_info->uncompressed_size <= 0) {
        return std::string();
    }
    // checked before memory is taken for it
    if (file_info->uncompressed_size >= PATH_MAX) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "symlink entry '%s' has a target that is too long",
            file_info->filename);
        return std::string();
    }

    SimpleRefHolder<BinaryNode> data(readContent(reader, has_password, &reader_user, "read target of symlink", counter,
        xsink));
    return data ? std::string(static_cast<const char*>(data->getPtr()), data->size()) : std::string();
}

QoreHashNode* QoreZipFile::createEntryInfo(mz_zip_file* file_info, ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(hashdeclZipEntryInfo, xsink), xsink);

    h->setKeyValue("name", new QoreStringNode(file_info->filename), xsink);
    h->setKeyValue("size", file_info->uncompressed_size, xsink);
    h->setKeyValue("compressed_size", file_info->compressed_size, xsink);

    // Convert time_t to date
    DateTimeNode* dt = DateTimeNode::makeAbsolute(
        currentTZ(),
        (int64)file_info->modified_date,
        0
    );
    h->setKeyValue("modified", dt, xsink);

    h->setKeyValue("crc32", (int64)file_info->crc, xsink);
    h->setKeyValue("compression_method", (int64)file_info->compression_method, xsink);

    // Check if directory (filename ends with /)
    size_t len = strlen(file_info->filename);
    bool is_dir = (len > 0 && file_info->filename[len - 1] == '/');
    h->setKeyValue("is_directory", is_dir, xsink);
    h->setKeyValue("is_encrypted", (bool)(file_info->flag & MZ_ZIP_FLAG_ENCRYPTED), xsink);

    h->setKeyValue("encryption_method", (int64)zip_encryption_method(file_info), xsink);

    // Symlink detection via Unix permission bits in external_fa
    uint8_t src_sys = MZ_HOST_SYSTEM(file_info->version_madeby);
    bool is_symlink = false;
    if (src_sys == MZ_HOST_SYSTEM_UNIX || src_sys == MZ_HOST_SYSTEM_OSX_DARWIN) {
        uint32_t unix_mode = (file_info->external_fa >> 16) & 0xFFFF;
        is_symlink = (unix_mode & 0170000) == 0120000;  // S_IFLNK
    }
    h->setKeyValue("is_symlink", is_symlink, xsink);

    // Unix permissions
    int64 perms = -1;
    if (src_sys == MZ_HOST_SYSTEM_UNIX || src_sys == MZ_HOST_SYSTEM_OSX_DARWIN) {
        perms = (file_info->external_fa >> 16) & 07777;
    }
    h->setKeyValue("permissions", perms, xsink);

    // Created-by system
    h->setKeyValue("created_by_system", (int64)src_sys, xsink);

    // Symlink target
    if (is_symlink && file_info->linkname && file_info->linkname[0] != '\0') {
        h->setKeyValue("link_target", new QoreStringNode(file_info->linkname), xsink);
    }

    if (file_info->comment && file_info->comment_size > 0) {
        h->setKeyValue("comment", new QoreStringNode(file_info->comment, file_info->comment_size, QCS_UTF8), xsink);
    }

    return h.release();
}

QoreListNode* QoreZipFile::entries(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    ZipCounter counter(getLimits(), archive_size, "listing ZIP archive entries");
    return listEntries(counter, xsink);
}

//! The memory for a ZipEntryInfo hash in a list, without its texts (measured: 2.2 KB with a short name)
constexpr int64 ZIP_INFO_SIZE = 2400;

//! The memory for the result of one entry in other lists and maps, without its texts
constexpr int64 ZIP_ITEM_SIZE = 1000;

QoreListNode* QoreZipFile::listEntries(ZipCounter& counter, ExceptionSink* xsink) {
    ReferenceHolder<QoreListNode> list(new QoreListNode(hashdeclZipEntryInfo->getTypeInfo(true)), xsink);

    takeReader();
    counter.startPass();
    int32_t err = mz_zip_reader_goto_first_entry(reader);
    while (err == MZ_OK) {
        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(reader, &file_info);
        if (err != MZ_OK) {
            break;
        }

        if (counter.addEntry(xsink)
            || counter.addMemory(ZIP_INFO_SIZE + 2 * (int64)file_info->filename_size + file_info->comment_size
                + (file_info->linkname ? strlen(file_info->linkname) : 0), file_info->filename, xsink)) {
            return nullptr;
        }
        list->push(createEntryInfo(file_info, xsink), xsink);
        err = mz_zip_reader_goto_next_entry(reader);
    }

    if (err != MZ_END_OF_LIST && err != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "error reading archive entries: %d", err);
        return nullptr;
    }

    return list.release();
}

int64 QoreZipFile::count(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return -1;
    }

    ZipCounter counter(getLimits(), archive_size, "counting ZIP archive entries");
    int64 count = 0;
    takeReader();
    int32_t err = mz_zip_reader_goto_first_entry(reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            return -1;
        }
        count++;
        err = mz_zip_reader_goto_next_entry(reader);
    }

    return count;
}

bool QoreZipFile::hasEntry(const char* name, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return false;
    }

    ZipCounter counter(getLimits(), archive_size, "searching for ZIP archive entry");
    return !locate(name, counter, xsink);
}

int QoreZipFile::locate(const char* name, ZipCounter& counter, ExceptionSink* xsink) {
    takeReader();
    counter.startPass();
    int32_t err = mz_zip_reader_goto_first_entry(reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            return -1;
        }
        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(reader, &file_info);
        if (err != MZ_OK) {
            break;
        }
        // a backslash and a slash are the same here
        if (!mz_zip_path_compare(file_info->filename, name, 0)) {
            return 0;
        }
        err = mz_zip_reader_goto_next_entry(reader);
    }
    return 1;
}

mz_zip_file* QoreZipFile::locateEx(const char* name, ZipCounter& counter, ExceptionSink* xsink) {
    int rc = locate(name, counter, xsink);
    if (rc) {
        if (rc > 0) {
            xsink->raiseException("ZIP-ERROR", "entry '%s' not found", name);
        }
        return nullptr;
    }
    mz_zip_file* file_info = nullptr;
    if (mz_zip_reader_entry_get_info(reader, &file_info) != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "failed to get entry info for '%s'", name);
        return nullptr;
    }
    return file_info;
}

int32_t ZipEntryReader::open() {
    mz_zip_file* info = nullptr;
    int32_t err = mz_zip_reader_entry_get_info(reader, &info);
    if (err != MZ_OK) {
        return err;
    }
    if ((info->flag & MZ_ZIP_FLAG_ENCRYPTED) && !has_password) {
        return MZ_PASSWORD_ERROR;
    }
    size = info->uncompressed_size;
    crc = info->crc;
    has_crc = zip_has_checksum(info);
    err = mz_zip_reader_entry_open(reader);
    is_open = err == MZ_OK;
    if (is_open && user) {
        *user = this;
    }
    return err;
}

int32_t ZipEntryReader::read(void* buf, int32_t len) {
    assert(!lost());
    if (!is_open) {
        return ended ? 0 : MZ_PARAM_ERROR;
    }
    int32_t rc = mz_zip_reader_entry_read(reader, buf, len);
    if (rc > 0) {
        count += rc;
        sum = mz_crypt_crc32_update(sum, static_cast<const uint8_t*>(buf), rc);
        if (count <= size) {
            return rc;
        }
        // longer than the archive says
        rc = MZ_CRC_ERROR;
    }
    int32_t err = MZ_OK;
    if (!rc) {
        // the authentication code of AES entries
        void* zip_handle = nullptr;
        err = mz_zip_reader_get_zip_handle(reader, &zip_handle);
        if (err == MZ_OK) {
            err = mz_zip_entry_read_auth(zip_handle);
        }
    }
    int32_t close_err = close();
    if (rc < 0) {
        return rc;
    }
    if (err == MZ_OK) {
        err = close_err;
    }
    if (err == MZ_OK && (count != size || (has_crc && sum != crc))) {
        err = MZ_CRC_ERROR;
    }
    ended = err == MZ_OK;
    return err;
}

int32_t ZipEntryReader::close() {
    if (!is_open) {
        return MZ_OK;
    }
    bool is_lost = lost();
    is_open = false;
    if (is_lost) {
        // the reader is at the entry of somebody else
        return MZ_OK;
    }
    if (user) {
        *user = nullptr;
    }
    return mz_zip_reader_entry_close(reader);
}

BinaryNode* QoreZipFile::readContent(void* reader, bool has_password, ZipEntryReader** user, const char* what,
                                     ZipCounter& counter, ExceptionSink* xsink) {
    mz_zip_file* file_info = nullptr;
    int32_t err = mz_zip_reader_entry_get_info(reader, &file_info);
    if (err != MZ_OK) {
        raiseMzError(xsink, err, what, nullptr, nullptr, false);
        return nullptr;
    }
    std::string name = file_info->filename;
    bool encrypted = file_info->flag & MZ_ZIP_FLAG_ENCRYPTED;
    int64 size = file_info->uncompressed_size;

    ZipEntryReader entry(reader, has_password, user);
    err = entry.open();
    if (err != MZ_OK) {
        raiseMzError(xsink, err, what, name.c_str(), nullptr, encrypted);
        return nullptr;
    }
    SimpleRefHolder<BinaryNode> data(new BinaryNode);
    // memory is taken for what is there, not for what the archive says
    std::vector<char> buf((size_t)std::min<int64>(std::max<int64>(size, 1), 1024 * 1024));
    int32_t rc;
    while ((rc = entry.read(buf.data(), (int32_t)buf.size())) > 0) {
        if (counter.addBytes(rc, name.c_str(), xsink)) {
            return nullptr;
        }
        data->append(buf.data(), rc);
    }
    if (rc < 0) {
        raiseMzError(xsink, rc, what, name.c_str(), nullptr, encrypted);
        return nullptr;
    }
    return data.release();
}

BinaryNode* QoreZipFile::read(const char* name, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    ZipCounter counter(getLimits(), archive_size, "reading ZIP archive entry");
    mz_zip_file* file_info = locateEx(name, counter, xsink);
    if (!file_info || counter.addContent(file_info->uncompressed_size, name, xsink)) {
        return nullptr;
    }

    // Pre-check: encrypted entries need a password. Without it, minizip-ng falls through to the
    // decompressor with raw ciphertext and produces cryptic MZ_DATA_ERRORs or (for STORE entries)
    // silently returns ciphertext — raise a clear error before any I/O.
    if ((file_info->flag & MZ_ZIP_FLAG_ENCRYPTED) && password.empty()) {
        xsink->raiseException("ZIP-PASSWORD-ERROR",
            "entry '%s' is encrypted but no password was provided", name);
        return nullptr;
    }

    if (!password.empty()) {
        mz_zip_reader_set_password(reader, password.c_str());
    }

    return readContent(reader, !password.empty(), &reader_user, "read", counter, xsink);
}

//! Returns true if the name of an entry is the one of a directory
static bool zip_is_dir_name(const mz_zip_file* file_info) {
    size_t len = strlen(file_info->filename);
    return len && file_info->filename[len - 1] == '/';
}

QoreHashNode* QoreZipFile::readAll(const QoreListNode* names, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    std::unordered_set<std::string> name_set;
    if (names) {
        ConstListIterator li(names);
        while (li.next()) {
            QoreStringValueHelper str(li.getValue());
            name_set.emplace(str->c_str(), str->size());
        }
    }

    if (!password.empty()) {
        mz_zip_reader_set_password(reader, password.c_str());
    }

    ZipCounter counter(getLimits(), archive_size, "reading ZIP archive entries");
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(binaryTypeInfo), xsink);
    takeReader();
    int32_t err = mz_zip_reader_goto_first_entry(reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            return nullptr;
        }
        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(reader, &file_info);
        if (err != MZ_OK) {
            break;
        }
        std::string name = file_info->filename;
        if (!zip_is_dir_name(file_info) && (!names || name_set.count(name)) && !h->existsKey(name.c_str())) {
            if (counter.addContent(file_info->uncompressed_size, name.c_str(), xsink)
                || counter.addMemory(ZIP_ITEM_SIZE + 2 * (int64)name.size(), name.c_str(), xsink)) {
                return nullptr;
            }
            if ((file_info->flag & MZ_ZIP_FLAG_ENCRYPTED) && password.empty()) {
                xsink->raiseException("ZIP-PASSWORD-ERROR",
                    "entry '%s' is encrypted but no password was provided", name.c_str());
                return nullptr;
            }
            SimpleRefHolder<BinaryNode> data(readContent(reader, !password.empty(), &reader_user, "read", counter,
                xsink));
            if (!data) {
                return nullptr;
            }
            h->setKeyValue(name.c_str(), data.release(), xsink);
        }
        err = mz_zip_reader_goto_next_entry(reader);
    }
    if (err != MZ_END_OF_LIST) {
        xsink->raiseException("ZIP-ERROR", "error reading archive entries: %d", err);
        return nullptr;
    }
    return h.release();
}

QoreStringNode* QoreZipFile::readText(const char* name, const char* encoding, ExceptionSink* xsink) {
    SimpleRefHolder<BinaryNode> bin(read(name, xsink));
    if (*xsink || !bin) {
        return nullptr;
    }

    const QoreEncoding* enc = encoding ? QEM.findCreate(encoding) : QCS_UTF8;
    return new QoreStringNode((const char*)bin->getPtr(), bin->size(), enc);
}

QoreHashNode* QoreZipFile::getEntry(const char* name, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    ZipCounter counter(getLimits(), archive_size, "searching for ZIP archive entry");
    mz_zip_file* file_info = locateEx(name, counter, xsink);
    return file_info ? createEntryInfo(file_info, xsink) : nullptr;
}

void QoreZipFile::parseAddOptions(const QoreHashNode* opts, int16_t& compression_method, int16_t& compression_level,
                                   std::string& entry_password, std::string& comment, int64& modified_time,
                                   int& encryption_method, ExceptionSink* xsink) {
    compression_method = MZ_COMPRESS_METHOD_DEFLATE;
    compression_level = MZ_COMPRESS_LEVEL_DEFAULT;
    modified_time = 0;
    // -1 = not set; when a password is provided without an explicit method, applyEncryption() picks
    // ZIP_EM_TRAD_PKWARE so archives open in Windows Explorer's built-in ZIP handler by default.
    // Callers who need stronger encryption must explicitly request ZIP_EM_AES_{128,192,256}.
    encryption_method = -1;

    if (!opts) {
        return;
    }

    QoreValue v = opts->getKeyValue("compression_method");
    if (!v.isNothing()) {
        compression_method = (int16_t)v.getAsBigInt();
    }

    v = opts->getKeyValue("compression_level");
    if (!v.isNothing()) {
        compression_level = (int16_t)v.getAsBigInt();
    }

    v = opts->getKeyValue("password");
    if (!v.isNothing() && v.getType() == NT_STRING) {
        QoreStringValueHelper str(v);
        entry_password.assign(str->c_str(), str->size());
    }

    v = opts->getKeyValue("comment");
    if (!v.isNothing() && v.getType() == NT_STRING) {
        QoreStringValueHelper str(v);
        comment.assign(str->c_str(), str->size());
    }

    v = opts->getKeyValue("modified");
    if (!v.isNothing() && v.getType() == NT_DATE) {
        modified_time = v.get<const DateTimeNode>()->getEpochSecondsUTC();
    }

    v = opts->getKeyValue("encryption_method");
    if (!v.isNothing()) {
        encryption_method = (int)v.getAsBigInt();
    }
}

void QoreZipFile::applyEncryption(void* writer, const std::string& pwd, int encryption_method,
                                   mz_zip_file* file_info) {
    if (pwd.empty() || encryption_method == ZIP_EM_NONE) {
        // No password or encryption explicitly disabled — clear any prior writer encryption state.
        mz_zip_writer_set_password(writer, nullptr);
        mz_zip_writer_set_aes(writer, 0);
        if (file_info) {
            file_info->aes_version = 0;
            file_info->aes_strength = 0;
        }
        return;
    }

    mz_zip_writer_set_password(writer, pwd.c_str());

    // Default (encryption_method == -1) is PKWARE ZipCrypto for maximum Windows compatibility.
    // Windows Explorer's built-in ZIP support does not decrypt AES; users must explicitly opt in.
    if (encryption_method == -1 || encryption_method == ZIP_EM_TRAD_PKWARE) {
        mz_zip_writer_set_aes(writer, 0);
        if (file_info) {
            file_info->aes_version = 0;
            file_info->aes_strength = 0;
        }
        return;
    }

    // ZIP_EM_AES_256 or any other AES value — default to strongest
    uint8_t strength = MZ_AES_STRENGTH_256;
    if (encryption_method == ZIP_EM_AES_128) {
        strength = MZ_AES_STRENGTH_128;
    } else if (encryption_method == ZIP_EM_AES_192) {
        strength = MZ_AES_STRENGTH_192;
    }
    // for the entries that the writer makes itself; patches/minizip-aes-strength.patch
    mz_zip_writer_set_aes(writer, strength);
    if (file_info) {
        file_info->aes_version = MZ_AES_VERSION;
        file_info->aes_strength = strength;
    }
}

void QoreZipFile::raiseMzError(ExceptionSink* xsink, int32_t err, const char* context,
                                const char* entry_name, const char* destPath, bool entry_encrypted) {
    // MZ_PASSWORD_ERROR is raised by AES decryption when the password is wrong.
    // MZ_CRC_ERROR is raised by PKWARE ZipCrypto when the password is wrong (CRC check fails at
    // end-of-stream because the decrypted bytes didn't match the original CRC).
    // It compares one byte before; if that is right by chance, compressed data can also end with MZ_DATA_ERROR or
    // MZ_BUF_ERROR.
    const char* err_class = "ZIP-ERROR";
    const char* reason = nullptr;
    if (isPasswordError(err, entry_encrypted)) {
        err_class = "ZIP-PASSWORD-ERROR";
        reason = "no password, wrong password, or damaged data";
    }

    if (entry_name && destPath) {
        if (reason) {
            xsink->raiseException(err_class, "failed to %s entry '%s' to '%s': %s (minizip error %d)",
                context, entry_name, destPath, reason, err);
        } else {
            xsink->raiseException(err_class, "failed to %s entry '%s' to '%s': minizip error %d",
                context, entry_name, destPath, err);
        }
    } else if (entry_name) {
        if (reason) {
            xsink->raiseException(err_class, "failed to %s entry '%s': %s (minizip error %d)",
                context, entry_name, reason, err);
        } else {
            xsink->raiseException(err_class, "failed to %s entry '%s': minizip error %d",
                context, entry_name, err);
        }
    } else if (destPath) {
        if (reason) {
            xsink->raiseException(err_class, "failed to %s to '%s': %s (minizip error %d)",
                context, destPath, reason, err);
        } else {
            xsink->raiseException(err_class, "failed to %s to '%s': minizip error %d",
                context, destPath, err);
        }
    } else {
        if (reason) {
            xsink->raiseException(err_class, "failed to %s: %s (minizip error %d)",
                context, reason, err);
        } else {
            xsink->raiseException(err_class, "failed to %s: minizip error %d", context, err);
        }
    }
}

bool QoreZipFile::checkPasswordAvailableUnlocked(const std::string& pwd, const QoreListNode* names,
                                                  ZipCounter& counter, ExceptionSink* xsink) {
    if (!pwd.empty()) {
        return true;
    }

    // Build requested-name set for targeted extracts (empty = scan all entries)
    std::unordered_set<std::string> wanted;
    if (names) {
        ConstListIterator li(names);
        while (li.next()) {
            QoreValue v = li.getValue();
            if (v.getType() == NT_STRING) {
                QoreStringValueHelper str(v);
                wanted.emplace(str->c_str(), str->size());
            }
        }
    }

    counter.startPass();
    int32_t err = mz_zip_reader_goto_first_entry(reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            mz_zip_reader_goto_first_entry(reader);
            return false;
        }
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader, &info) != MZ_OK || !info) {
            break;
        }
        if (info->flag & MZ_ZIP_FLAG_ENCRYPTED) {
            if (wanted.empty() || wanted.count(info->filename)) {
                xsink->raiseException("ZIP-PASSWORD-ERROR",
                    "entry '%s' is encrypted but no password was provided", info->filename);
                // Rewind so later iteration starts clean
                mz_zip_reader_goto_first_entry(reader);
                return false;
            }
        }
        err = mz_zip_reader_goto_next_entry(reader);
    }
    // Rewind
    mz_zip_reader_goto_first_entry(reader);
    return true;
}

//! Checks if the policy allows to read a path
static bool zip_can_read(const std::string& path, ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    return !smh || smh->checkFilesystemAccess(path.empty() ? "." : path.c_str(), QSEC_READ, xsink);
}

//! Returns the real path of an open file, or an empty string if it cannot be found
static std::string zip_real_path(int fd) {
#ifdef F_GETPATH
    std::vector<char> buf(PATH_MAX);
    return fcntl(fd, F_GETPATH, buf.data()) ? std::string() : std::string(buf.data());
#else
    std::vector<char> buf(PATH_MAX);
    const std::string link = "/proc/self/fd/" + std::to_string(fd);
    ssize_t size = readlink(link.c_str(), buf.data(), buf.size());
    struct stat st[2];
    // the name of a file that has none any more says so, and so is that of no file
    std::string rv(buf.data(), size > 0 && size < (ssize_t)buf.size() ? size : 0);
    return !rv.empty() && !stat(rv.c_str(), &st[0]) && !fstat(fd, &st[1]) && st[0].st_dev == st[1].st_dev
        && st[0].st_ino == st[1].st_ino ? rv : std::string();
#endif
}

//! Asks the policy for the real path of what was opened, as a link on the way to it can change meanwhile
static bool zip_can_read_opened(int fd, const char* path, ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (!smh) {
        return true;
    }
    const std::string real = zip_real_path(fd);
    if (real.empty()) {
        xsink->raiseException("ZIP-ERROR", "failed to add '%s': its real path cannot be found", path);
        return false;
    }
    ExceptionSink denied;
    if (!smh->checkFilesystemAccess(real.c_str(), QSEC_READ, &denied)) {
        // the caller only gets to know the path that it gave
        denied.clear();
        xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "Access to '%s' denied: it was replaced by a link to a path "
            "that the security policy does not permit to read", path);
        return false;
    }
    return true;
}

//! Opens a file whose content is added to an archive; links are followed
/**

    @param st set to the information about the file

    @return the descriptor, or -1 for an exception
*/
static int zip_open_source(const char* path, struct stat& st, ExceptionSink* xsink) {
    if (!zip_can_read(path, xsink) || qore_check_cancel(xsink, "adding file to ZIP archive")) {
        return -1;
    }
    // a device can do something when it is opened, so it is only opened if it was a file before
    if (stat(path, &st)) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add file '%s'", path);
        return -1;
    }
    bool regular = S_ISREG(st.st_mode);
    ZipFdHolder fd(regular ? open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1);
    if (regular && (fd.get() < 0 || fstat(fd.get(), &st))) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add file '%s'", path);
        return -1;
    }
    if (!regular || !S_ISREG(st.st_mode)) {
        xsink->raiseException("ZIP-ERROR", "failed to add file '%s': it is not a regular file", path);
        return -1;
    }
    return zip_can_read_opened(fd.get(), path, xsink) ? fd.release() : -1;
}

//! Adds an open file or directory
/** As mz_zip_writer_add_file(), but it can be stopped, and all information is that of the open file. The entry has
    exactly the size that is given: what is added to the file meanwhile is not read, and it is an error if it gets
    shorter.

    @param fd the file or directory
    @param st the information about it
    @param name the name of the entry; slashes at its start are left out
    @param path its path, for messages
    @param file_info has the options for the entry

    @return a minizip error code; an exception can be raised, too
*/
static int32_t zip_add_opened(void* writer, int fd, const struct stat& st, const char* name, const char* path,
                              mz_zip_file file_info, ZipCounter& counter, ExceptionSink* xsink) {
    const bool is_dir = S_ISDIR(st.st_mode);
    file_info.version_madeby = MZ_VERSION_MADEBY;
    file_info.flag = MZ_ZIP_FLAG_UTF8;
    file_info.filename = name + strspn(name, "/\\");
    file_info.uncompressed_size = is_dir ? 0 : st.st_size;
    file_info.modified_date = st.st_mtime;
    file_info.accessed_date = st.st_atime;
    // the high bytes are the mode, the low byte always has DOS attributes
    uint32_t dos_attributes = 0;
    if (mz_zip_attrib_convert(MZ_HOST_SYSTEM(file_info.version_madeby), st.st_mode, MZ_HOST_SYSTEM_MSDOS,
            &dos_attributes) == MZ_OK) {
        file_info.external_fa = dos_attributes;
    }
    file_info.external_fa |= (uint32_t)st.st_mode << 16;
    if (is_dir) {
        return mz_zip_writer_add_info(writer, nullptr, nullptr, &file_info);
    }

    struct Source {
        int fd;
        int64 left;
        const char* path;
        ZipCounter& counter;
        ExceptionSink* xsink;
    } source{fd, (int64)st.st_size, path, counter, xsink};
    auto read_chunk = [](void* stream, void* dest, int32_t size) -> int32_t {
        auto& src = *static_cast<Source*>(stream);
        size = (int32_t)std::min<int64>(size, src.left);
        if (!size) {
            return 0;
        }
        ssize_t rc;
        do {
            rc = read(src.fd, dest, size);
        } while (rc < 0 && errno == EINTR);
        if (rc < 0) {
            src.xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to read '%s'", src.path);
            return MZ_READ_ERROR;
        }
        if (!rc) {
            src.xsink->raiseException("ZIP-ERROR", "failed to read '%s': the file got shorter while it was added",
                src.path);
            return MZ_READ_ERROR;
        }
        src.left -= rc;
        return src.counter.addWork(rc, src.xsink) ? MZ_INTERNAL_ERROR : (int32_t)rc;
    };
    return mz_zip_writer_add_info(writer, &source, read_chunk, &file_info);
}

void QoreZipFile::add(const char* name, const BinaryNode* data, const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    addUnlocked(name, data, opts, xsink);
}

void QoreZipFile::addUnlocked(const char* name, const BinaryNode* data, const QoreHashNode* opts,
                              ExceptionSink* xsink) {
    // Check for interrupt before adding entry
    if (qore_check_cancel(xsink, "adding entry to ZIP archive")) {
        return;
    }

    int16_t compression_method, compression_level;
    std::string entry_password, comment;
    int64 modified_time;
    int encryption_method;
    parseAddOptions(opts, compression_method, compression_level, entry_password, comment, modified_time,
                     encryption_method, xsink);
    if (*xsink) {
        return;
    }

    mz_zip_file file_info;
    memset(&file_info, 0, sizeof(file_info));
    file_info.filename = name;
    file_info.compression_method = compression_method;
    file_info.modified_date = modified_time ? modified_time : time(nullptr);
    file_info.uncompressed_size = data->size();

    if (!comment.empty()) {
        file_info.comment = comment.c_str();
        file_info.comment_size = (uint16_t)comment.size();
    }

    applyEncryption(writer, entry_password, encryption_method, &file_info);

    mz_zip_writer_set_compress_method(writer, compression_method);
    mz_zip_writer_set_compress_level(writer, compression_level);

    WriteGuard guard(*this);
    int32_t err = zip_write_data(writer, data, &file_info, xsink);
    if (err == MZ_OK) {
        guard.keep(xsink);
    } else if (!*xsink && !raiseMemory(xsink)) {
        xsink->raiseException("ZIP-ERROR", "failed to add entry '%s': error %d", name, err);
    }
}

void QoreZipFile::addText(const char* name, const QoreStringNode* text, const char* encoding,
                           const QoreHashNode* opts, ExceptionSink* xsink) {
    // Convert to specified encoding if necessary (can be done without lock)
    TempEncodingHelper teh(text, encoding ? QEM.findCreate(encoding) : QCS_UTF8, xsink);
    if (*xsink) {
        return;
    }

    SimpleRefHolder<BinaryNode> bin(new BinaryNode());
    bin->append(teh->c_str(), teh->size());

    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    addUnlocked(name, *bin, opts, xsink);
}

void QoreZipFile::addFile(const char* name, const char* filepath, const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    int16_t compression_method, compression_level;
    std::string entry_password, comment;
    int64 modified_time;
    int encryption_method;
    parseAddOptions(opts, compression_method, compression_level, entry_password, comment, modified_time,
                     encryption_method, xsink);
    if (*xsink) {
        return;
    }

    ZipCounter counter(getLimits(), INT64_MAX, "adding file to ZIP archive");
    struct stat st;
    ZipFdHolder fd(zip_open_source(filepath, st, xsink));
    if (fd.get() < 0) {
        return;
    }
    if (isArchive(st)) {
        xsink->raiseException("ZIP-ERROR", "failed to add file '%s' as '%s': it is the archive itself", filepath,
            name);
        return;
    }
    if (counter.addBytes(st.st_size, filepath, xsink)) {
        return;
    }

    mz_zip_file file_info = {};
    file_info.compression_method = compression_method;
    applyEncryption(writer, entry_password, encryption_method, &file_info);
    mz_zip_writer_set_compress_method(writer, compression_method);
    mz_zip_writer_set_compress_level(writer, compression_level);

    WriteGuard guard(*this);
    int32_t err = zip_add_opened(writer, fd.get(), st, name, filepath, file_info, counter, xsink);
    if (err == MZ_OK) {
        guard.keep(xsink);
    } else if (!*xsink && !raiseMemory(xsink)) {
        xsink->raiseException("ZIP-ERROR", "failed to add file '%s' as '%s': error %d", filepath, name, err);
    }
}

void QoreZipFile::addDirectory(const char* name, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    // Ensure name ends with /
    std::string dir_name = name;
    if (dir_name.empty() || dir_name.back() != '/') {
        dir_name += '/';
    }

    mz_zip_file file_info;
    memset(&file_info, 0, sizeof(file_info));
    file_info.filename = dir_name.c_str();
    file_info.compression_method = MZ_COMPRESS_METHOD_STORE;
    file_info.modified_date = time(nullptr);
    file_info.external_fa = (0x10 << 16);  // Directory attribute for DOS/Windows (high 16 bits)
    file_info.uncompressed_size = 0;
    file_info.compressed_size = 0;

    // Use entry API for directories
    WriteGuard guard(*this);
    int32_t err = mz_zip_writer_entry_open(writer, &file_info);
    if (err != MZ_OK) {
        if (!raiseMemory(xsink)) {
            xsink->raiseException("ZIP-ERROR", "failed to add directory '%s': error %d", name, err);
        }
        return;
    }

    err = mz_zip_writer_entry_close(writer);
    if (err >= 0) {
        guard.keep(xsink);
    } else if (!raiseMemory(xsink)) {
        xsink->raiseException("ZIP-ERROR", "failed to close directory entry '%s': error %d", name, err);
    }
}

// Helper struct for diff() entry tracking
struct ZipDiffEntryRef {
    size_t index;
    int64 crc32;
};

//! The new file that takes the place of an archive when it is complete, and is removed otherwise
class ZipNewArchive {
public:
    DLLLOCAL explicit ZipNewArchive(const char* target) : target(target), path(std::string(target) + ".XXXXXX") {
    }

    ZipNewArchive(const ZipNewArchive&) = delete;
    ZipNewArchive& operator=(const ZipNewArchive&) = delete;

    DLLLOCAL ~ZipNewArchive() {
        if (fd >= 0) {
            close(fd);
        }
        if (created) {
            unlink(path.c_str());
        }
    }

    DLLLOCAL const char* getPath() const {
        return path.c_str();
    }

    //! Makes a file that was not there, next to the archive; only its owner can use it until it is complete
    DLLLOCAL int create(QoreSandboxManagerHelper& smh, ExceptionSink* xsink) {
        if (smh && !smh->checkFilesystemAccess(path.c_str(), QSEC_WRITE | QSEC_CREATE | QSEC_DELETE, xsink)) {
            return -1;
        }
        struct stat st;
        if (stat(target, &st)) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to open archive '%s'", target);
            return -1;
        }
        mode = st.st_mode & 07777;
        fd = mkostemp(&path[0], O_CLOEXEC);
        if (fd < 0) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to make a new file for archive '%s'", target);
            return -1;
        }
        created = true;
        return 0;
    }

    //! Puts the file in the place of the archive, with its permissions
    DLLLOCAL int commit(ExceptionSink* xsink) {
        if (fchmod(fd, mode)) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to set the permissions of the new file for archive "
                "'%s'", target);
            return -1;
        }
        if (rename(path.c_str(), target)) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to replace archive '%s'", target);
            return -1;
        }
        created = false;
        return 0;
    }

private:
    const char* target;
    std::string path;
    //! the permissions of the archive
    mode_t mode = 0;
    //! the new file; it stays open for its permissions
    int fd = -1;
    bool created = false;
};

//! What an entry is
enum class ZipExtractType {
    File,
    Directory,
    Link,
};

//! An entry that is to be extracted, with its place
struct ZipExtractItem {
    //! its position in the central directory
    int64_t pos;
    //! the name in the archive
    std::string name;
    //! the path for the caller: the destination directory and the entry's name there
    std::string out_path;
    //! its place below the destination directory, without links
    std::string place;
    //! the target of a link
    std::string target;
    ZipExtractType type;
    bool encrypted;
};

//! The entries to extract
struct ZipExtractPlan {
    //! the destination directory as given
    std::string dest;
    //! its real path; empty if it does not exist yet
    std::string real_dest;
    bool overwrite = false;
    bool preserve_paths = true;
    bool allow_symlinks = false;
    std::string password;
    std::string strip_prefix;
    std::string add_prefix;
    ResolvedCallReferenceNode* entry_callback = nullptr;
    std::vector<ZipExtractItem> items;
    //! what is made at which place; the items do not move any more when it is filled
    std::map<std::string, const ZipExtractItem*> places;
    //! the real directories of the directories of the entries, both below the destination
    std::unordered_map<std::string, std::string> dirs;
};

static std::string zip_join(const std::string& dir, const std::string& name) {
    if (dir.empty()) {
        return name;
    }
    return dir.back() == '/' ? dir + name : dir + "/" + name;
}

void QoreZipFile::parseExtractOptions(const QoreHashNode* opts, ZipExtractPlan& plan) {
    if (!opts) {
        return;
    }

    QoreValue v = opts->getKeyValue("password");
    if (!v.isNothing() && v.getType() == NT_STRING) {
        QoreStringValueHelper str(v);
        plan.password.assign(str->c_str(), str->size());
    }

    v = opts->getKeyValue("overwrite");
    if (!v.isNothing()) {
        plan.overwrite = v.getAsBool();
    }

    v = opts->getKeyValue("preserve_paths");
    if (!v.isNothing()) {
        plan.preserve_paths = v.getAsBool();
    }

    v = opts->getKeyValue("allow_symlinks");
    if (!v.isNothing()) {
        plan.allow_symlinks = v.getAsBool();
    }

    v = opts->getKeyValue("strip_prefix");
    if (!v.isNothing() && v.getType() == NT_STRING) {
        QoreStringValueHelper str(v);
        plan.strip_prefix.assign(str->c_str(), str->size());
    }

    v = opts->getKeyValue("add_prefix");
    if (!v.isNothing() && v.getType() == NT_STRING) {
        QoreStringValueHelper str(v);
        plan.add_prefix.assign(str->c_str(), str->size());
    }

    v = opts->getKeyValue("entry_callback");
    if (!v.isNothing() && (v.getType() == NT_FUNCREF || v.getType() == NT_RUNTIME_CLOSURE)) {
        plan.entry_callback = const_cast<ResolvedCallReferenceNode*>(v.get<const ResolvedCallReferenceNode>());
    }
}

int QoreZipFile::planEntries(ZipExtractPlan& plan, const std::unordered_set<std::string>* name_set,
                             ZipCounter& counter, ExceptionSink* xsink) {
    counter.startPass();
    void* zip_handle = nullptr;
    int32_t err = mz_zip_reader_get_zip_handle(reader, &zip_handle);
    if (err == MZ_OK) {
        err = mz_zip_reader_goto_first_entry(reader);
    }
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            return -1;
        }

        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(reader, &file_info);
        if (err != MZ_OK) {
            break;
        }

        // the whole name: a NUL in it is refused, and does not end it
        std::string name(file_info->filename, file_info->filename_size);
        if (name_set && name_set->find(name.c_str()) == name_set->end()) {
            err = mz_zip_reader_goto_next_entry(reader);
            continue;
        }
        if (checkEntryName(name, xsink)) {
            return -1;
        }

        ZipExtractItem item;
        item.pos = mz_zip_get_entry(zip_handle);
        item.encrypted = (file_info->flag & MZ_ZIP_FLAG_ENCRYPTED) != 0;
        item.type = isSymlinkEntry() ? ZipExtractType::Link
            : mz_zip_entry_is_dir(zip_handle) == MZ_OK ? ZipExtractType::Directory : ZipExtractType::File;

        // links are skipped by default
        if (item.type == ZipExtractType::Link && !plan.allow_symlinks) {
            err = mz_zip_reader_goto_next_entry(reader);
            continue;
        }

        std::string resolved = name;
        if (!plan.strip_prefix.empty() && !resolved.compare(0, plan.strip_prefix.size(), plan.strip_prefix)) {
            resolved.erase(0, plan.strip_prefix.size());
            // Remove leading slash after stripping
            if (!resolved.empty() && resolved[0] == '/') {
                resolved.erase(0, 1);
            }
        }
        if (!plan.preserve_paths) {
            size_t pos = resolved.rfind('/');
            if (pos != std::string::npos) {
                resolved.erase(0, pos + 1);
            }
        }
        // Skip empty names (can happen after stripping), and the destination directory itself
        if (resolved.empty() || (item.type == ZipExtractType::Directory && splitPath(resolved).empty())) {
            err = mz_zip_reader_goto_next_entry(reader);
            continue;
        }
        if (!plan.add_prefix.empty()) {
            resolved = zip_join(plan.add_prefix, resolved);
        }
        // the options can make another path of it
        if (checkEntryName(resolved, xsink)) {
            return -1;
        }

        if (item.type == ZipExtractType::Link) {
            item.target = getSymlinkTarget(!plan.password.empty(), counter, xsink);
            if (*xsink) {
                return -1;
            }
        }
        item.name = std::move(name);
        item.out_path = zip_join(plan.dest, resolved);
        if (item.out_path.size() >= PATH_MAX) {
            xsink->raiseException("ZIP-ERROR", "failed to extract an entry: its path is too long: it has " QLLD
                " bytes, "
                "and the system allows less than %d", (int64)item.out_path.size(), PATH_MAX);
            return -1;
        }
        // the path is in the plan, in its maps, and in the lists of the result
        if (counter.addMemory(ZIP_ITEM_SIZE + 8 * (int64)item.out_path.size() + (int64)item.name.size()
                + (int64)item.target.size(), item.name.c_str(), xsink)) {
            return -1;
        }
        item.place = std::move(resolved);
        plan.items.push_back(std::move(item));

        err = mz_zip_reader_goto_next_entry(reader);
    }

    if (err != MZ_END_OF_LIST) {
        xsink->raiseException("ZIP-ERROR", "error iterating archive entries: %d", err);
        return -1;
    }
    return 0;
}

//! Returns the path below the destination of a real path, if it is there
static bool zip_below(const std::string& real_dest, const std::string& real, std::string& place) {
    if (real == real_dest) {
        place.clear();
        return true;
    }
    size_t len = real_dest == "/" ? 0 : real_dest.size();
    if (real.size() <= len + 1 || real.compare(0, len, real_dest, 0, len) || real[len] != '/') {
        return false;
    }
    place = real.substr(len + 1);
    return true;
}

int QoreZipFile::planDirectory(ZipExtractPlan& plan, const std::string& name, const std::vector<std::string>& comps,
                               size_t count, std::string& real, ExceptionSink* xsink) {
    std::string dir;
    for (size_t i = 0; i < count; ++i) {
        dir = zip_join(dir, comps[i]);
    }
    auto known = plan.dirs.find(dir);
    if (known != plan.dirs.end()) {
        real = known->second;
        return 0;
    }

    real.clear();
    // if a directory does not exist, there is nothing below it
    bool exists = !plan.real_dest.empty();
    for (size_t i = 0; i < count; ++i) {
        std::string next = zip_join(real, comps[i]);
        if (exists) {
            std::string path = zip_join(plan.real_dest, next);
            struct stat st;
            if (lstat(path.c_str(), &st)) {
                if (errno != ENOENT) {
                    xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to extract entry '%s': cannot look at '%s'",
                        name.c_str(), path.c_str());
                    return -1;
                }
                exists = false;
            } else if (S_ISLNK(st.st_mode)) {
                // a link that is there already is followed if it leads to a directory below the destination
                std::unique_ptr<char, decltype(&free)> rp(realpath(path.c_str(), nullptr), &free);
                if (!rp || !zip_below(plan.real_dest, rp.get(), next)) {
                    xsink->raiseException("ZIP-SECURITY-ERROR", "cannot extract entry '%s': '%s' is a symbolic link "
                        "that does not lead to a directory below '%s'", name.c_str(), path.c_str(),
                        plan.dest.c_str());
                    return -1;
                }
                if (stat(path.c_str(), &st)) {
                    st.st_mode = 0;
                }
            }
            if (exists && !S_ISDIR(st.st_mode)) {
                xsink->raiseException("ZIP-ERROR", "cannot extract entry '%s': '%s' is not a directory",
                    name.c_str(), path.c_str());
                return -1;
            }
        }
        real = std::move(next);
    }
    plan.dirs.emplace(std::move(dir), real);
    return 0;
}

//! Reads the target of a link; returns false if it cannot be read as a whole
static bool zip_read_link(const std::string& path, std::string& target) {
    target.resize(PATH_MAX);
    ssize_t size = readlink(path.c_str(), &target[0], target.size());
    if (size < 0 || (size_t)size >= target.size()) {
        return false;
    }
    target.resize(size);
    return true;
}

//! One way that the target of a link can lead
struct ZipLinkWay {
    //! The place reached, below the destination; it never has a link in it, so ".." leads to the directory above it
    std::string at;
    //! The names to go, the next one is the last
    std::vector<std::string> todo;

    //! Puts the names of a link's target before the others
    DLLLOCAL void add(const std::string& target) {
        std::vector<std::string> comps = QoreZipFile::splitPath(target);
        todo.insert(todo.end(), comps.rbegin(), comps.rend());
    }

    //! Goes to the directory above; returns false if that is not below the destination
    DLLLOCAL bool up() {
        if (at.empty()) {
            return false;
        }
        size_t pos = at.rfind('/');
        at.erase(pos == std::string::npos ? 0 : pos);
        return true;
    }
};

static int zip_long_way(const ZipExtractItem& item, ExceptionSink* xsink) {
    xsink->raiseException("ZIP-SECURITY-ERROR", "symlink entry '%s' target '%s' leads to a path that is too long",
        item.name.c_str(), item.target.c_str());
    return -1;
}

int QoreZipFile::followLink(const ZipExtractPlan& plan, const ZipExtractItem& item, ExceptionSink* xsink) {
    std::vector<ZipLinkWay> ways(1);
    ways[0].at = item.place;
    ways[0].up();
    ways[0].add(item.target);
    const std::string& root = plan.real_dest.empty() ? plan.dest : plan.real_dest;
    // for all ways together: what the system follows
    int links = 0;
    size_t steps = 0;
    while (!ways.empty()) {
        ZipLinkWay& way = ways.back();
        if (way.todo.empty()) {
            ways.pop_back();
            continue;
        }
        if (!(++steps % 100) && qore_check_cancel(xsink, "checking ZIP archive links")) {
            return -1;
        }
        if (steps > PATH_MAX) {
            return zip_long_way(item, xsink);
        }
        std::string comp = std::move(way.todo.back());
        way.todo.pop_back();
        if (comp == "..") {
            if (!way.up()) {
                return 1;
            }
            continue;
        }
        size_t parent = way.at.size();
        if (parent) {
            way.at += '/';
        }
        way.at += comp;
        if (root.size() + 1 + way.at.size() >= PATH_MAX) {
            return zip_long_way(item, xsink);
        }

        // what is there already
        bool exists = false;
        bool old_link = false;
        std::string old_target;
        if (!plan.real_dest.empty()) {
            std::string path = zip_join(plan.real_dest, way.at);
            struct stat st;
            if (!lstat(path.c_str(), &st)) {
                exists = true;
                old_link = S_ISLNK(st.st_mode);
            } else if (errno != ENOENT && errno != ENOTDIR) {
                xsink->raiseErrnoException("ZIP-ERROR", errno, "cannot check symlink entry '%s': cannot look at '%s'",
                    item.name.c_str(), path.c_str());
                return -1;
            }
            if (old_link) {
                if (!zip_read_link(path, old_target)) {
                    xsink->raiseException("ZIP-SECURITY-ERROR", "cannot check symlink entry '%s': the symbolic link "
                        "'%s' cannot be read", item.name.c_str(), path.c_str());
                    return -1;
                }
            }
        }

        // the entry that gets this place: it counts beside an old object that it replaces, as the old one is there
        // until then, and stays after an error
        const ZipExtractItem* entry = nullptr;
        if (!exists || plan.overwrite) {
            auto i = plan.places.find(way.at);
            if (i != plan.places.end()) {
                entry = i->second;
            }
        }
        bool new_link = entry && entry->type == ZipExtractType::Link;
        if (old_link && new_link && old_target == entry->target) {
            new_link = false;
        }
        if (!old_link && !new_link) {
            continue;
        }
        links += old_link + new_link;
        if (links > 40) {
            xsink->raiseException("ZIP-SECURITY-ERROR", "symlink entry '%s' target '%s' leads through too many "
                "symbolic links", item.name.c_str(), item.target.c_str());
            return -1;
        }

        // a link of the archive in the place of something else makes a second way
        bool both = exists && new_link;
        ZipLinkWay other;
        if (both) {
            other = way;
        }
        if (old_link) {
            if (old_target[0] == '/') {
                std::string below;
                if (!zip_below(plan.real_dest, old_target, below)) {
                    return 1;
                }
                way.at.clear();
                way.add(below);
            } else {
                way.at.erase(parent);
                way.add(old_target);
            }
        }
        if (new_link) {
            ZipLinkWay& w = both ? other : way;
            w.at.erase(parent);
            w.add(entry->target);
        }
        // "way" is not valid after this
        if (both) {
            ways.push_back(std::move(other));
        }
    }
    return 0;
}

int QoreZipFile::checkLinkTarget(const ZipExtractPlan& plan, const ZipExtractItem& item, ExceptionSink* xsink) {
    const char* reason = nullptr;
    if (item.target.empty()) {
        reason = "has no valid target";
    } else if (item.target.find('\0') != std::string::npos) {
        reason = "has a target with a NUL character";
    } else if (item.target[0] == '/') {
        reason = "has an absolute target";
    } else if (item.target.size() >= PATH_MAX) {
        reason = "has a target that is too long";
    }
    if (reason) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "symlink entry '%s' %s", item.name.c_str(), reason);
        return -1;
    }

    // ".." is allowed at the start only: after another name, which can be a link, it leads to a directory that the text
    // does not tell
    std::vector<std::string> todo = splitPath(item.target);
    bool start = true;
    for (const std::string& comp : todo) {
        if (comp != "..") {
            start = false;
        } else if (!start) {
            xsink->raiseException("ZIP-SECURITY-ERROR", "symlink entry '%s' target '%s' has '..' after a name",
                item.name.c_str(), item.target.c_str());
            return -1;
        }
    }

    int rc = followLink(plan, item, xsink);
    if (rc > 0) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "symlink entry '%s' target '%s' resolves outside destination "
            "directory '%s'", item.name.c_str(), item.target.c_str(), plan.dest.c_str());
    }
    return rc ? -1 : 0;
}

//! Only files and links are replaced, not directories, devices or sockets
static bool zip_can_replace(mode_t mode) {
    return S_ISREG(mode) || S_ISLNK(mode);
}

static int zip_too_long(const ZipExtractItem& item, ExceptionSink* xsink) {
    xsink->raiseException("ZIP-ERROR", "cannot extract entry '%s': the path or a name in it is too long",
        item.name.c_str());
    return -1;
}

int QoreZipFile::planPlaces(ZipExtractPlan& plan, QoreSandboxManagerHelper& smh, ExceptionSink* xsink) {
    {
        std::unique_ptr<char, decltype(&free)> rp(realpath(plan.dest.c_str(), nullptr), &free);
        if (rp) {
            plan.real_dest = rp.get();
        } else if (errno != ENOENT) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to extract archive to '%s'", plan.dest.c_str());
            return -1;
        }
    }

    bool have_links = false;
    for (ZipExtractItem& item : plan.items) {
        if (qore_check_cancel(xsink, "checking ZIP archive entries")) {
            return -1;
        }
        std::vector<std::string> comps = splitPath(item.place);
        if (comps.empty()) {
            xsink->raiseException("ZIP-SECURITY-ERROR", "archive entry '%s' names no file", item.name.c_str());
            return -1;
        }
        // the path must be one that the caller can use, also if the directories are made one by one
        if (item.out_path.size() >= PATH_MAX
                || std::any_of(comps.begin(), comps.end(), [](const std::string& c) { return c.size() > NAME_MAX; })) {
            return zip_too_long(item, xsink);
        }
        std::string dir;
        if (planDirectory(plan, item.name, comps, item.type == ZipExtractType::Directory ? comps.size()
                : comps.size() - 1, dir, xsink)) {
            return -1;
        }
        item.place = item.type == ZipExtractType::Directory ? std::move(dir) : zip_join(dir, comps.back());
        have_links |= item.type == ZipExtractType::Link;

        // the real path must be one that the caller can use, too
        if (zip_join(plan.real_dest.empty() ? plan.dest : plan.real_dest, item.place).size() >= PATH_MAX) {
            return zip_too_long(item, xsink);
        }

        // the policy can have other rules below the destination
        if (smh && !smh->checkFilesystemAccess(zip_join(plan.real_dest.empty() ? plan.dest : plan.real_dest,
                item.place).c_str(), QSEC_WRITE | QSEC_CREATE, xsink)) {
            return -1;
        }

        if (plan.overwrite && item.type != ZipExtractType::Directory && !plan.real_dest.empty()) {
            std::string path = zip_join(plan.real_dest, item.place);
            struct stat st;
            if (!lstat(path.c_str(), &st) && !zip_can_replace(st.st_mode)) {
                xsink->raiseException("ZIP-ERROR", "cannot extract entry '%s': '%s' is not a file",
                    item.name.c_str(), path.c_str());
                return -1;
            }
        }

        // a directory that is there already through a link can be the destination itself
        if (item.place.empty()) {
            continue;
        }
        auto i = plan.places.emplace(item.place, &item);
        // two files of the same name are handled like a file that is there already
        if (!i.second && (i.first->second->type != item.type || item.type == ZipExtractType::Link)) {
            bool link = item.type == ZipExtractType::Link || i.first->second->type == ZipExtractType::Link;
            xsink->raiseException(link ? "ZIP-SECURITY-ERROR" : "ZIP-ERROR", "archive entry '%s' has the same place "
                "as another entry of another kind", item.name.c_str());
            return -1;
        }
    }

    // nothing is below a file or a link of the archive
    for (const auto& i : plan.places) {
        if (i.second->type == ZipExtractType::Directory) {
            continue;
        }
        std::string below = i.first + "/";
        auto next = plan.places.lower_bound(below);
        if (next != plan.places.end() && !next->first.compare(0, below.size(), below)) {
            bool link = i.second->type == ZipExtractType::Link;
            xsink->raiseException(link ? "ZIP-SECURITY-ERROR" : "ZIP-ERROR", "archive entry '%s' is below '%s', which "
                "is a %s in the archive", next->first.c_str(), i.first.c_str(), link ? "symbolic link" : "file");
            return -1;
        }
    }

    if (have_links) {
        for (const ZipExtractItem& item : plan.items) {
            if (item.type == ZipExtractType::Link
                    && (qore_check_cancel(xsink, "checking ZIP archive links") || checkLinkTarget(plan, item, xsink))) {
                return -1;
            }
        }
    }
    return 0;
}

int32_t QoreZipFile::gotoItem(const ZipExtractItem& item) {
    void* zip_handle = nullptr;
    int32_t err = mz_zip_reader_get_zip_handle(reader, &zip_handle);
    if (err != MZ_OK) {
        return err;
    }
    // a callback can have left a stream open, also at this entry
    takeReader();
    // the items are in the order of the archive, so the entry comes after the current one, if the callback did not use
    // the archive, too; otherwise it is searched from the start
    for (bool from_start : {false, true}) {
        err = from_start ? mz_zip_reader_goto_first_entry(reader) : MZ_OK;
        while (err == MZ_OK) {
            if (mz_zip_get_entry(zip_handle) == item.pos) {
                mz_zip_file* file_info = nullptr;
                err = mz_zip_reader_entry_get_info(reader, &file_info);
                if (err == MZ_OK && !item.name.compare(0, std::string::npos, file_info->filename,
                        file_info->filename_size)) {
                    return MZ_OK;
                }
                break;
            }
            err = mz_zip_reader_goto_next_entry(reader);
        }
    }
    return err == MZ_OK || err == MZ_END_OF_LIST ? MZ_EXIST_ERROR : err;
}

//! Makes a directory with those above it if it is not there; mz_dir_make() cannot be used for "/"
static int32_t zip_make_dir(const std::string& path, ZipCounter& counter) {
    struct stat st;
    if (!stat(path.c_str(), &st) && S_ISDIR(st.st_mode)) {
        return MZ_OK;
    }
    int32_t err = mz_dir_make(path.c_str());
    if (err == MZ_OK) {
        counter.addWritten(path);
    }
    return err;
}

//! The flags to open a directory that files are made in; it needs no right to read where the system can do without
#if defined(O_PATH)
constexpr int zip_dir_flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
#elif defined(O_SEARCH)
constexpr int zip_dir_flags = O_SEARCH | O_DIRECTORY | O_CLOEXEC;
#else
constexpr int zip_dir_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#endif

//! Opens a directory below an open one, and makes it if it does not exist; never follows a link
/** @param path its path, which is noted if it is made
    @param entry the name of the entry that it is made for

    @return the descriptor, or -1 with an exception, or with errno
*/
static int zip_open_dir(int dirfd, const char* name, const std::string& path, const char* entry, ZipCounter& counter,
                        ExceptionSink* xsink) {
    constexpr int flags = zip_dir_flags | O_NOFOLLOW;
    int fd = openat(dirfd, name, flags);
    if (fd < 0 && errno == ENOENT) {
        if (counter.addPath(path, entry, xsink)) {
            return -1;
        }
        if (!mkdirat(dirfd, name, 0755)) {
            counter.addWritten(path);
        } else if (errno != EEXIST) {
            return -1;
        }
        fd = openat(dirfd, name, flags);
    }
    return fd;
}

//! A new file or link in an open directory; it is removed if it does not get its name
class ZipNewFile {
public:
    DLLLOCAL explicit ZipNewFile(int dirfd) : dirfd(dirfd) {
    }

    ZipNewFile(const ZipNewFile&) = delete;
    ZipNewFile& operator=(const ZipNewFile&) = delete;

    DLLLOCAL ~ZipNewFile() {
        if (created) {
            unlinkat(dirfd, name.c_str(), 0);
        }
    }

    //! Makes the file; returns its descriptor, or -1 with errno
    DLLLOCAL int create() {
        // always a new file: a link of this name is not followed
        return make([this]() {
            return openat(dirfd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        });
    }

    //! Makes a link; returns 0, or -1 with errno
    DLLLOCAL int createLink(const char* target) {
        return make([this, target]() {
            return symlinkat(target, dirfd, name.c_str());
        });
    }

    //! Gives it its name; returns 0, or -1 with errno
    /** @param leaf the name
        @param replace true to replace a file or link of this name; otherwise it is an error if there is one
    */
    DLLLOCAL int commit(const char* leaf, bool replace) {
        if (!replace) {
            if (!linkat(dirfd, name.c_str(), dirfd, leaf, 0)) {
                // the destructor removes the other name
                return 0;
            }
            if (errno == EEXIST) {
                return -1;
            }
            // the file system has no hard links, or none of this kind
            struct stat st;
            if (!fstatat(dirfd, leaf, &st, AT_SYMLINK_NOFOLLOW)) {
                errno = EEXIST;
                return -1;
            }
        }
        if (renameat(dirfd, name.c_str(), dirfd, leaf)) {
            return -1;
        }
        created = false;
        return 0;
    }

private:
    int dirfd;
    std::string name;
    bool created = false;

    //! Calls the function with new names until one is free
    template <typename F>
    DLLLOCAL int make(F func) {
        static std::atomic<unsigned> sequence{0};
        for (int i = 0; i < 1000; ++i) {
            struct timespec now = {};
            clock_gettime(CLOCK_REALTIME, &now);
            char buf[80];
            snprintf(buf, sizeof(buf), ".qore-zip-%lx-%x-%lx", (unsigned long)getpid(), ++sequence,
                (unsigned long)now.tv_nsec);
            name = buf;
            int rc = func();
            if (rc >= 0) {
                created = true;
                return rc;
            }
            if (errno != EEXIST) {
                return -1;
            }
        }
        return -1;
    }
};

int QoreZipFile::writeItem(const ZipExtractPlan& plan, const ZipExtractItem& item, int dirfd, const char* leaf,
                           ZipCounter& counter, ExceptionSink* xsink) {
    auto sys_error = [&](int err) -> int {
        xsink->raiseErrnoException("ZIP-ERROR", err, "failed to extract entry '%s' to '%s'", item.name.c_str(),
            item.out_path.c_str());
        return -1;
    };

    struct stat st;
    bool exists = !fstatat(dirfd, leaf, &st, AT_SYMLINK_NOFOLLOW);
    if (exists) {
        if (!plan.overwrite) {
            return 0;
        }
        if (!zip_can_replace(st.st_mode)) {
            xsink->raiseException("ZIP-ERROR", "cannot extract entry '%s': '%s' is not a file", item.name.c_str(),
                item.out_path.c_str());
            return -1;
        }
    } else if (errno != ENOENT) {
        return sys_error(errno);
    }

    ZipNewFile file(dirfd);
    if (item.type == ZipExtractType::Link) {
        return file.createLink(item.target.c_str()) || file.commit(leaf, exists) ? sys_error(errno) : 1;
    }

    int32_t err = gotoItem(item);
    if (err != MZ_OK) {
        raiseMzError(xsink, err, "extract", item.name.c_str(), item.out_path.c_str(), item.encrypted);
        return -1;
    }
    setReaderPassword(plan.password);

    ZipFdHolder fd(file.create());
    if (fd.get() < 0) {
        return sys_error(errno);
    }

    ZipEntryReader entry(reader, !plan.password.empty(), &reader_user);
    err = entry.open();
    if (err == MZ_OK) {
        std::vector<char> buf(65536);
        while ((err = entry.read(buf.data(), (int32_t)buf.size())) > 0) {
            if (counter.addBytes(err, item.name.c_str(), xsink)) {
                return -1;
            }
            for (int32_t pos = 0; pos < err;) {
                ssize_t rc = write(fd.get(), buf.data() + pos, err - pos);
                if (rc >= 0) {
                    pos += rc;
                } else if (errno != EINTR) {
                    return sys_error(errno);
                }
            }
        }
    }
    if (err != MZ_OK) {
        raiseMzError(xsink, err, "extract", item.name.c_str(), item.out_path.c_str(), item.encrypted);
        return -1;
    }

    mz_zip_file* file_info = nullptr;
    if (mz_zip_reader_entry_get_info(reader, &file_info) == MZ_OK) {
        struct timespec times[2] = {};
        times[0].tv_sec = file_info->accessed_date;
        times[1].tv_sec = file_info->modified_date;
        futimens(fd.get(), times);
        uint32_t attrib = 0;
        if (mz_zip_attrib_convert(MZ_HOST_SYSTEM(file_info->version_madeby), file_info->external_fa,
                MZ_VERSION_MADEBY_HOST_SYSTEM, &attrib) == MZ_OK) {
            // an archive gives nobody the rights of another user
            fchmod(fd.get(), attrib & 0777);
        }
    }
    // an error of a file system that writes later (quota, network) can come here
    if (fd.reset() && errno != EINTR) {
        return sys_error(errno);
    }
    return file.commit(leaf, exists) ? sys_error(errno) : 1;
}

int QoreZipFile::extractIntern(ZipExtractPlan& plan, const QoreListNode* names,
                               const std::unordered_set<std::string>* name_set, QoreSandboxManagerHelper& smh,
                               QoreListNode* extracted, QoreListNode* skipped, ZipCounter& counter,
                               ExceptionSink* xsink) {
    takeReader();

    // Pre-check: any encrypted entry without a password → clear error, no I/O.
    if (!checkPasswordAvailableUnlocked(plan.password, names, counter, xsink)) {
        return -1;
    }
    // the reader keeps the pointer only
    ON_BLOCK_EXIT([this]() {
        setReaderPassword(std::string());
    });
    setReaderPassword(plan.password);

    // everything is checked before anything is written
    if (planEntries(plan, name_set, counter, xsink) || planPlaces(plan, smh, xsink)) {
        return -1;
    }
    if (plan.items.empty()) {
        return 0;
    }

    int32_t err = zip_make_dir(plan.dest, counter);
    if (err != MZ_OK) {
        raiseMzError(xsink, err, "extract archive", nullptr, plan.dest.c_str(), false);
        return -1;
    }
    // the directory that was looked at, if there was one
    ZipFdHolder dest(open(plan.real_dest.empty() ? plan.dest.c_str() : plan.real_dest.c_str(),
        zip_dir_flags));
    if (dest.get() < 0) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to extract archive to '%s'", plan.dest.c_str());
        return -1;
    }

    for (const ZipExtractItem& item : plan.items) {
        if (qore_check_cancel(xsink, "extracting ZIP archive")) {
            return -1;
        }
        if (plan.entry_callback) {
            ReferenceHolder<QoreListNode> args(new QoreListNode(stringTypeInfo), xsink);
            args->push(new QoreStringNode(item.name), xsink);
            // the callback can use the archive, also with other threads, or wait for them
            setReaderPassword(std::string());
            ++callbacks;
            rwlock.unlock();
            ON_BLOCK_EXIT([this]() {
                rwlock.wrlock();
                --callbacks;
            });
            plan.entry_callback->execValue(*args, xsink).discard(xsink);
            if (*xsink) {
                return -1;
            }
        }

        std::vector<std::string> comps = splitPath(item.place);
        size_t count = item.type == ZipExtractType::Directory ? comps.size() : comps.size() - 1;
        ZipFdHolder dir;
        std::string dir_path = plan.dest;
        for (size_t i = 0; i < count; ++i) {
            dir_path = zip_join(dir_path, comps[i]);
            int fd = zip_open_dir(i ? dir.get() : dest.get(), comps[i].c_str(), dir_path, item.name.c_str(), counter,
                xsink);
            if (fd < 0) {
                if (*xsink) {
                    return -1;
                }
                xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to extract entry '%s' to '%s'",
                    item.name.c_str(), item.out_path.c_str());
                return -1;
            }
            dir.reset(fd);
        }
        if (item.type == ZipExtractType::Directory) {
            continue;
        }
        int rc = writeItem(plan, item, count ? dir.get() : dest.get(), comps.back().c_str(), counter, xsink);
        if (rc < 0) {
            return -1;
        }
        if (rc) {
            counter.addWritten(item.out_path);
            extracted->push(new QoreStringNode(item.out_path), xsink);
        } else if (skipped) {
            skipped->push(new QoreStringNode(item.out_path), xsink);
        }
    }
    return *xsink ? -1 : 0;
}

void QoreZipFile::addSymlink(const char* name, const char* target, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    mz_zip_file file_info;
    memset(&file_info, 0, sizeof(file_info));
    file_info.filename = name;
    file_info.linkname = target;
    file_info.compression_method = MZ_COMPRESS_METHOD_STORE;
    file_info.modified_date = time(nullptr);
    // Set Unix symlink attribute (0120000 = S_IFLNK) in upper 16 bits of external_fa
    file_info.external_fa = (0120777 << 16);
    file_info.version_madeby = (3 << 8);  // Unix

    WriteGuard guard(*this);
    int32_t err = mz_zip_writer_entry_open(writer, &file_info);
    if (err != MZ_OK) {
        if (!raiseMemory(xsink)) {
            xsink->raiseException("ZIP-ERROR", "failed to add symlink entry '%s': error %d", name, err);
        }
        return;
    }

    // Write the symlink target as the entry's data content
    err = mz_zip_writer_entry_write(writer, target, strlen(target));
    int32_t close_err = mz_zip_writer_entry_close(writer);
    if (err >= 0) {
        err = close_err;
    }
    if (err >= 0) {
        guard.keep(xsink);
    } else if (!raiseMemory(xsink)) {
        xsink->raiseException("ZIP-ERROR", "failed to write symlink target for '%s': error %d", name, err);
    }
}

QoreListNode* QoreZipFile::verify(const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    ZipCounter counter(getLimits(), archive_size, "verifying ZIP archive");

    // Apply password if provided
    std::string verify_pwd;
    // the reader keeps the pointer only
    ON_BLOCK_EXIT([this]() {
        setReaderPassword(std::string());
    });
    if (opts) {
        QoreValue v = opts->getKeyValue("password");
        if (!v.isNothing() && v.getType() == NT_STRING) {
            QoreStringValueHelper str(v);
            verify_pwd.assign(str->c_str(), str->size());
            setReaderPassword(verify_pwd);
        }
    }

    takeReader();

    // Pre-check: encrypted entries without a password can't be verified — raise before reading.
    if (!checkPasswordAvailableUnlocked(verify_pwd, nullptr, counter, xsink)) {
        return nullptr;
    }

    ReferenceHolder<QoreListNode> results(new QoreListNode(hashdeclZipVerifyResult->getTypeInfo(true)), xsink);

    char buf[65536];
    counter.startPass();
    int32_t err = mz_zip_reader_goto_first_entry(reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            return nullptr;
        }

        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(reader, &file_info);
        if (err != MZ_OK) {
            break;
        }

        // Skip directories
        if (zip_is_dir_name(file_info)) {
            err = mz_zip_reader_goto_next_entry(reader);
            continue;
        }
        std::string name = file_info->filename;
        if (counter.addMemory(ZIP_ITEM_SIZE + (int64)name.size(), name.c_str(), xsink)) {
            return nullptr;
        }

        ReferenceHolder<QoreHashNode> result(new QoreHashNode(hashdeclZipVerifyResult, xsink), xsink);
        result->setKeyValue("name", new QoreStringNode(name), xsink);

        ZipEntryReader entry(reader, !verify_pwd.empty(), &reader_user);
        int32_t entry_err = entry.open();
        const char* action = "open";
        if (entry_err == MZ_OK) {
            action = "read";
            while ((entry_err = entry.read(buf, sizeof(buf))) > 0) {
                if (counter.addBytes(entry_err, name.c_str(), xsink)) {
                    return nullptr;
                }
            }
        }
        result->setKeyValue("valid", entry_err == MZ_OK, xsink);
        if (entry_err != MZ_OK) {
            result->setKeyValue("error", entry_err == MZ_CRC_ERROR ? new QoreStringNode("CRC mismatch")
                : new QoreStringNodeMaker("failed to %s entry: error %d", action, entry_err), xsink);
        }

        results->push(result.release(), xsink);
        err = mz_zip_reader_goto_next_entry(reader);
    }

    if (err != MZ_END_OF_LIST && err != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "error iterating archive entries: %d", err);
        return nullptr;
    }

    return results.release();
}

QoreHashNode* QoreZipFile::extractAll(const char* destPath, const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    // Check filesystem sandbox access before writing to destination
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(destPath, QSEC_WRITE | QSEC_CREATE, xsink)) {
        return nullptr;
    }

    ZipCounter counter(getLimits(), archive_size, "extracting ZIP archive");
    ZipExtractPlan plan;
    plan.dest = destPath;
    parseExtractOptions(opts, plan);

    ReferenceHolder<QoreListNode> extracted(new QoreListNode(stringTypeInfo), xsink);
    ReferenceHolder<QoreListNode> skipped(new QoreListNode(stringTypeInfo), xsink);
    if (extractIntern(plan, nullptr, nullptr, smh, *extracted, *skipped, counter, xsink)) {
        return nullptr;
    }

    ReferenceHolder<QoreHashNode> result(new QoreHashNode(hashdeclZipExtractResult, xsink), xsink);
    int64 extracted_count = extracted->size();
    int64 skipped_count = skipped->size();
    result->setKeyValue("extracted", extracted.release(), xsink);
    result->setKeyValue("skipped", skipped.release(), xsink);
    result->setKeyValue("extracted_count", extracted_count, xsink);
    result->setKeyValue("skipped_count", skipped_count, xsink);
    return result.release();
}

QoreListNode* QoreZipFile::extractEntries(const char* destPath, const QoreListNode* entryNames,
                                           const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    // Check filesystem sandbox access before writing to destination
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(destPath, QSEC_WRITE | QSEC_CREATE, xsink)) {
        return nullptr;
    }

    ZipCounter counter(getLimits(), archive_size, "extracting ZIP archive entries");
    ZipExtractPlan plan;
    plan.dest = destPath;
    parseExtractOptions(opts, plan);

    // Build set of requested entry names for O(1) lookup
    std::unordered_set<std::string> name_set;
    if (entryNames) {
        ConstListIterator li(entryNames);
        while (li.next()) {
            QoreValue v = li.getValue();
            if (v.getType() == NT_STRING) {
                QoreStringValueHelper str(v);
                name_set.emplace(str->c_str(), str->size());
            }
        }
        // If the list was provided but empty, return empty result immediately
        if (name_set.empty()) {
            return new QoreListNode(stringTypeInfo);
        }
    }

    ReferenceHolder<QoreListNode> extracted(new QoreListNode(stringTypeInfo), xsink);
    if (extractIntern(plan, entryNames, entryNames ? &name_set : nullptr, smh, *extracted, nullptr, counter, xsink)) {
        return nullptr;
    }
    return extracted.release();
}

//! A file or directory that addPath() has found
struct ZipFoundPath {
    //! a directory has a slash at its end
    std::string path;
    //! where the name in its directory starts
    size_t name;
    //! the number of directories below the first one that it is in
    size_t depth;
    dev_t dev;
    ino_t ino;
    //! -1 for a directory
    int64 size;

    //! Returns the name without slashes at its end
    DLLLOCAL std::string getName() const {
        size_t end = path.find_last_not_of('/');
        return end == std::string::npos || end < name ? path.substr(name, 1) : path.substr(name, end + 1 - name);
    }

    DLLLOCAL bool isSame(const struct stat& st) const {
        return st.st_dev == dev && st.st_ino == ino && (size < 0 ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
    }
};

//! Goes from directory to directory by their descriptors, so that no part of a path is looked up twice
/** Another thread or process can replace a directory with a link meanwhile. Each directory is opened in the one that it
    was found in, and the way back is checked, too. One descriptor is open at a time, beside the one for the start, as a
    tree can be deeper than the number of files that a process can open.

    The paths must be given in the order in which they were found: each directory before what it contains.
*/
class ZipPathWalker {
public:
    static constexpr int Directory = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;

    //! Sets the directory of the paths with a depth of 0; without it, this is the current one
    DLLLOCAL void setStart(int fd) {
        start.reset(fd);
    }

    //! Goes to the directory of a path
    /** @return its descriptor, which stays with this object, or -1 for an exception
    */
    DLLLOCAL int goTo(const ZipFoundPath& path, ExceptionSink* xsink) {
        while (dirs.size() > path.depth) {
            dirs.pop_back();
            if (dirs.empty()) {
                break;
            }
            dir.reset(openat(dir.get(), "..", Directory));
            struct stat st;
            if (dir.get() < 0 || fstat(dir.get(), &st) || st.st_dev != dirs.back().first
                || st.st_ino != dirs.back().second) {
                raiseReplaced(path.path, xsink);
                return -1;
            }
        }
        assert(dirs.size() == path.depth);
        return !dirs.empty() ? dir.get() : start.get() >= 0 ? start.get() : AT_FDCWD;
    }

    //! Goes into a directory; takes its descriptor
    DLLLOCAL void enter(ZipFdHolder& fd, const struct stat& st) {
        dir.reset(fd.release());
        dirs.emplace_back(st.st_dev, st.st_ino);
    }

    DLLLOCAL static void raiseReplaced(const std::string& path, ExceptionSink* xsink) {
        xsink->raiseException("ZIP-ERROR", "failed to add path '%s': it was replaced or moved", path.c_str());
    }

private:
    ZipFdHolder start;
    //! the current directory, if it is not the first one
    ZipFdHolder dir;
    //! what the directories on the way to it are
    std::vector<std::pair<dev_t, ino_t>> dirs;
};

//! Puts the paths of what is in a directory into a list
/** @param fd the directory
    @param dir its path, with a slash at its end, or an empty string for the current one
    @param depth the depth of what is in it
    @param pattern if not nullptr, only names that match it

    @return 0 for OK, -1 for an exception
*/
static int zip_read_dir(int fd, const std::string& dir, size_t depth, const GlobPattern* pattern,
                        std::vector<ZipFoundPath>& paths, ZipCounter& counter, ExceptionSink* xsink) {
    ZipFdHolder copy(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    std::unique_ptr<DIR, int (*)(DIR*)> d(copy.get() < 0 ? nullptr : fdopendir(copy.get()), &closedir);
    if (!d) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add directory '%s'", dir.c_str());
        return -1;
    }
    copy.release();
    size_t seen = 0;
    while (true) {
        errno = 0;
        const struct dirent* entry = readdir(d.get());
        if (!entry) {
            if (errno) {
                xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to read directory '%s'", dir.c_str());
                return -1;
            }
            return 0;
        }
        const char* name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) {
            continue;
        }
        if (pattern) {
            // names that do not match are not counted
            if (!(++seen % 100) && counter.checkCancel(xsink)) {
                return -1;
            }
            int rc = pattern->match(name, [&counter, xsink]() { return counter.checkCancel(xsink) != 0; });
            if (rc < 0) {
                return -1;
            }
            if (!rc) {
                continue;
            }
        }
        std::string path = dir + name;
        if (counter.addPath(path, path.c_str(), xsink)) {
            return -1;
        }
        paths.push_back({std::move(path), dir.size(), depth, 0, 0, 0});
    }
}

//! Finds the files and directories to add for a path; links are left out, and never followed
/** The policy is asked for each of them, and their content is counted, so that nothing is added if one is denied or
    a limit is reached.

    @param archive returns true for the archive that they are added to, which is left out
    @param paths the result: each directory comes before what it contains

    @return 0 for OK, -1 for an exception
*/
template <class IsArchive>
static int zip_find_paths(const char* path, ZipPathWalker& walker, std::vector<ZipFoundPath>& paths,
                          ZipCounter& counter, IsArchive&& archive, ExceptionSink* xsink) {
    // the last one is the next one to look at
    std::vector<ZipFoundPath> todo;
    std::string where = path;
    struct stat st;

    if (strchr(path, '*') && lstat(path, &st)) {
        // a name with "*" that does not exist is a pattern for the names in its directory
        size_t pos = where.rfind('/');
        const GlobPattern pattern(where.substr(pos == std::string::npos ? 0 : pos + 1));
        where.erase(pos == std::string::npos ? 0 : pos + 1);
        if (!zip_can_read(where, xsink)) {
            return -1;
        }
        // links on the way to it are followed
        int fd = open(where.empty() ? "." : where.c_str(), ZipPathWalker::Directory & ~O_NOFOLLOW);
        if (fd < 0) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add directory '%s'", where.c_str());
            return -1;
        }
        walker.setStart(fd);
        if (!zip_can_read_opened(fd, where.c_str(), xsink)) {
            return -1;
        }
        if (zip_read_dir(fd, where, 0, &pattern, todo, counter, xsink)) {
            return -1;
        }
    } else {
        if (!zip_can_read(where, xsink) || counter.addPath(where, path, xsink)) {
            return -1;
        }
        todo.push_back({std::move(where), 0, 0, 0, 0, 0});
    }

    while (!todo.empty()) {
        ZipFoundPath found = std::move(todo.back());
        todo.pop_back();
        const std::string name = found.getName();
        int parent = walker.goTo(found, xsink);
        if (parent == -1) {
            return -1;
        }
        // the system does not see how long the path is, as it only gets the name
        errno = ENAMETOOLONG;
        if (found.path.size() >= PATH_MAX || fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add path '%s'", found.path.c_str());
            return -1;
        }
        if (S_ISLNK(st.st_mode) || archive(st)) {
            continue;
        }
        if (!zip_can_read(found.path, xsink)) {
            return -1;
        }
        if (!S_ISDIR(st.st_mode) && (!S_ISREG(st.st_mode) || found.path.back() == '/')) {
            xsink->raiseException("ZIP-ERROR", "failed to add path '%s': it is not a file or directory",
                found.path.c_str());
            return -1;
        }
        if (S_ISREG(st.st_mode)) {
            found.dev = st.st_dev;
            found.ino = st.st_ino;
            found.size = st.st_size;
            if (counter.addBytes(found.size, found.path.c_str(), xsink)) {
                return -1;
            }
            paths.push_back(std::move(found));
            continue;
        }
        found.size = -1;
        if (found.path.back() != '/') {
            found.path += '/';
        }
        ZipFdHolder fd(openat(parent, name.c_str(), ZipPathWalker::Directory));
        if (fd.get() < 0 || fstat(fd.get(), &st)) {
            xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add directory '%s'", found.path.c_str());
            return -1;
        }
        // from here on, it is this directory
        found.dev = st.st_dev;
        found.ino = st.st_ino;
        if (!zip_can_read_opened(fd.get(), found.path.c_str(), xsink)) {
            return -1;
        }
        if (zip_read_dir(fd.get(), found.path, found.depth + 1, nullptr, todo, counter, xsink)) {
            return -1;
        }
        walker.enter(fd, st);
        paths.push_back(std::move(found));
    }
    return 0;
}

//! Adds a file or directory that was found with its path as the name
/** @param file_info has the options for the entry

    @return a minizip error code; an exception can be raised, too
*/
static int32_t zip_add_found(void* writer, const ZipFoundPath& found, ZipPathWalker& walker,
                             const mz_zip_file& file_info, ZipCounter& counter, ExceptionSink* xsink) {
    int parent = walker.goTo(found, xsink);
    if (parent == -1) {
        return MZ_OPEN_ERROR;
    }
    // it does not wait if it is a pipe now
    ZipFdHolder fd(openat(parent, found.getName().c_str(),
        found.size < 0 ? ZipPathWalker::Directory : O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st;
    if (fd.get() < 0 || fstat(fd.get(), &st)) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to add path '%s'", found.path.c_str());
        return MZ_OPEN_ERROR;
    }
    if (!found.isSame(st)) {
        ZipPathWalker::raiseReplaced(found.path, xsink);
        return MZ_OPEN_ERROR;
    }
    if (!zip_can_read_opened(fd.get(), found.path.c_str(), xsink)) {
        return MZ_OPEN_ERROR;
    }
    // it can be longer now
    if (found.size >= 0 && st.st_size > found.size
        && counter.addBytes(st.st_size - found.size, found.path.c_str(), xsink)) {
        return MZ_OPEN_ERROR;
    }
    // "/" itself has no name
    int32_t err = found.path.find_first_not_of("/\\") == std::string::npos ? MZ_OK
        : zip_add_opened(writer, fd.get(), st, found.path.c_str(), found.path.c_str(), file_info, counter, xsink);
    if (err == MZ_OK && found.size < 0) {
        walker.enter(fd, st);
    }
    return err;
}

void QoreZipFile::addPath(const char* path, const char* root_path, const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    int16_t compression_method, compression_level;
    std::string entry_password, comment;
    int64 modified_time;
    int encryption_method;
    parseAddOptions(opts, compression_method, compression_level, entry_password, comment, modified_time,
                     encryption_method, xsink);

    // everything is checked and counted before anything is added; there is no archive to compare the size with
    ZipCounter counter(getLimits(), INT64_MAX, "adding path to ZIP archive");
    ZipPathWalker walker;
    std::vector<ZipFoundPath> paths;
    if (*xsink || zip_find_paths(path, walker, paths, counter,
            [this](const struct stat& st) { return isArchive(st); }, xsink)) {
        return;
    }

    mz_zip_file file_info = {};
    file_info.compression_method = compression_method;
    applyEncryption(writer, entry_password, encryption_method, &file_info);
    mz_zip_writer_set_compress_method(writer, compression_method);
    mz_zip_writer_set_compress_level(writer, compression_level);

    // all or nothing
    WriteGuard guard(*this);
    size_t count = 0;
    for (const ZipFoundPath& found : paths) {
        if (!(count++ % 100) && counter.checkCancel(xsink)) {
            return;
        }
        int32_t err = zip_add_found(writer, found, walker, file_info, counter, xsink);
        if (*xsink) {
            return;
        }
        if (err != MZ_OK) {
            if (!raiseMemory(xsink)) {
                xsink->raiseException("ZIP-ERROR", "failed to add path '%s': cannot add '%s': error %d", path,
                    found.path.c_str(), err);
            }
            return;
        }
    }
    guard.keep(xsink);
}

void QoreZipFile::extractEntry(const char* name, const char* destPath, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return;
    }

    // Check filesystem sandbox access before writing to destination
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(destPath, QSEC_WRITE | QSEC_CREATE, xsink)) {
        return;
    }

    // Validate path for security
    if (checkEntryName(name, xsink)) {
        return;
    }

    ZipCounter counter(getLimits(), archive_size, "extracting ZIP archive entry");
    mz_zip_file* file_info = locateEx(name, counter, xsink);
    if (!file_info) {
        return;
    }

    // there is no option that allows a link here
    if (isSymlinkEntry()) {
        xsink->raiseException("ZIP-SECURITY-ERROR", "entry '%s' is a symbolic link; use extractEntries() with "
            "'allow_symlinks' to extract it", name);
        return;
    }

    if ((file_info->flag & MZ_ZIP_FLAG_ENCRYPTED) && password.empty()) {
        xsink->raiseException("ZIP-PASSWORD-ERROR",
            "entry '%s' is encrypted but no password was provided", name);
        return;
    }

    if (!password.empty()) {
        mz_zip_reader_set_password(reader, password.c_str());
    }

    // the path is the caller's: its directories are made and followed as they are
    std::string dir = destPath;
    void* zip_handle = nullptr;
    int32_t err = mz_zip_reader_get_zip_handle(reader, &zip_handle);
    if (err == MZ_OK && mz_zip_entry_is_dir(zip_handle) == MZ_OK) {
        err = zip_make_dir(destPath, counter);
        if (err != MZ_OK) {
            raiseMzError(xsink, err, "extract", name, destPath, false);
        }
        return;
    }
    size_t pos = dir.rfind('/');
    std::string leaf = pos == std::string::npos ? dir : dir.substr(pos + 1);
    dir = pos == std::string::npos ? "." : dir.substr(0, pos + 1);
    if (leaf.empty() || leaf == "." || leaf == "..") {
        xsink->raiseException("ZIP-ERROR", "cannot extract entry '%s' to '%s': the path names no file", name, destPath);
        return;
    }
    err = zip_make_dir(dir, counter);
    if (err != MZ_OK) {
        raiseMzError(xsink, err, "extract", name, destPath, false);
        return;
    }
    ZipFdHolder dirfd(open(dir.c_str(), zip_dir_flags));
    if (dirfd.get() < 0) {
        xsink->raiseErrnoException("ZIP-ERROR", errno, "failed to extract entry '%s' to '%s'", name, destPath);
        return;
    }

    // the file itself is written as by the other methods
    ZipExtractPlan plan;
    plan.overwrite = true;
    plan.password = password;
    ZipExtractItem item;
    item.pos = mz_zip_get_entry(zip_handle);
    item.name.assign(file_info->filename, file_info->filename_size);
    item.out_path = destPath;
    item.type = ZipExtractType::File;
    item.encrypted = file_info->flag & MZ_ZIP_FLAG_ENCRYPTED;
    writeItem(plan, item, dirfd.get(), leaf.c_str(), counter, xsink);
}

void QoreZipFile::deleteEntry(const char* name, ExceptionSink* xsink) {
    // Use replaceEntries() for deletion
    xsink->raiseException("ZIP-NOT-SUPPORTED", "use ZipFile::replaceEntries() for entry deletion; "
                          "in-place deletion is not supported by the underlying library");
}

QoreHashNode* QoreZipFile::replaceEntries(const char* archive_path, const QoreHashNode* replacements,
                                           const QoreListNode* delete_names, const char* pwd,
                                           const ZipLimitValues& limits, ExceptionSink* xsink) {
    // Check filesystem sandbox
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(archive_path, QSEC_READ | QSEC_WRITE, xsink)) {
        return nullptr;
    }

    if (qore_check_cancel(xsink, "replacing ZIP archive entries")) {
        return nullptr;
    }

    // Build sets for O(1) lookup
    std::unordered_set<std::string> delete_set;
    if (delete_names) {
        ConstListIterator li(delete_names);
        while (li.next()) {
            QoreValue v = li.getValue();
            if (v.getType() == NT_STRING) {
                QoreStringValueHelper str(v);
                delete_set.emplace(str->c_str(), str->size());
            }
        }
    }

    std::unordered_set<std::string> replace_set;
    if (replacements) {
        ConstHashIterator hi(replacements);
        while (hi.next()) {
            replace_set.insert(hi.getKey());
        }
    }

    std::string password = pwd ? pwd : "";

    ZipNewArchive archive(archive_path);
    if (archive.create(smh, xsink)) {
        return nullptr;
    }

    // Open source for reading
    void* src_reader = mz_zip_reader_create();
    if (!src_reader) {
        xsink->raiseException("ZIP-ERROR", "failed to create zip reader");
        return nullptr;
    }

    if (!password.empty()) {
        mz_zip_reader_set_password(src_reader, password.c_str());
    }
    int64 archive_size = 0;
    if (zip_open_file(src_reader, archive_path, limits, archive_size, xsink)) {
        return nullptr;
    }

    // Open dest for writing
    void* dst_writer = mz_zip_writer_create();
    if (!dst_writer) {
        mz_zip_reader_close(src_reader);
        mz_zip_reader_delete(&src_reader);
        xsink->raiseException("ZIP-ERROR", "failed to create zip writer");
        return nullptr;
    }

    int32_t err = mz_zip_writer_open_file(dst_writer, archive.getPath(), 0, 0);
    if (err != MZ_OK) {
        mz_zip_writer_delete(&dst_writer);
        mz_zip_reader_close(src_reader);
        mz_zip_reader_delete(&src_reader);
        xsink->raiseException("ZIP-ERROR", "failed to create temp archive '%s': error %d", archive.getPath(), err);
        return nullptr;
    }

    int64 replaced_count = 0;
    int64 deleted_count = 0;
    int64 copied_count = 0;

    // Iterate source entries
    ZipCounter counter(limits, archive_size, "replacing ZIP archive entries");
    err = mz_zip_reader_goto_first_entry(src_reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            break;
        }

        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(src_reader, &file_info);
        if (err != MZ_OK) {
            break;
        }

        std::string entry_name = file_info->filename;

        if (delete_set.count(entry_name)) {
            // Skip deleted entries
            ++deleted_count;
        } else if (replace_set.count(entry_name)) {
            // Write replacement data
            QoreValue rep_val = replacements->getKeyValue(entry_name.c_str());
            const BinaryNode* rep_data = nullptr;
            if (rep_val.getType() == NT_BINARY) {
                rep_data = rep_val.get<const BinaryNode>();
            } else if (rep_val.getType() == NT_HASH) {
                const QoreHashNode* rep_hash = rep_val.get<const QoreHashNode>();
                QoreValue data_val = rep_hash->getKeyValue("data");
                if (data_val.getType() == NT_BINARY) {
                    rep_data = data_val.get<const BinaryNode>();
                }
            }

            if (rep_data) {
                // the new content is encrypted as the entry is, so the password must be the one of the entry; the old
                // encryption compares one byte only when an entry is opened, so its content must be right, too
                int encryption_method = zip_encryption_method(file_info);
                if (encryption_method != ZIP_EM_NONE) {
                    ZipEntryReader entry(src_reader, !password.empty(), nullptr);
                    int32_t entry_err = entry.open();
                    if (entry_err == MZ_OK) {
                        std::vector<char> old_data(64 * 1024);
                        while ((entry_err = entry.read(old_data.data(), (int32_t)old_data.size())) > 0) {
                            if (counter.addBytes(entry_err, entry_name.c_str(), xsink)) {
                                break;
                            }
                        }
                    }
                    if (*xsink) {
                        break;
                    }
                    if (entry_err != MZ_OK) {
                        raiseMzError(xsink, entry_err, "replace", entry_name.c_str(), nullptr, true);
                        break;
                    }
                }

                mz_zip_file new_info;
                memset(&new_info, 0, sizeof(new_info));
                new_info.filename = entry_name.c_str();
                new_info.compression_method = file_info->compression_method;
                new_info.modified_date = time(nullptr);
                new_info.uncompressed_size = rep_data->size();

                mz_zip_writer_set_compress_method(dst_writer, file_info->compression_method);
                applyEncryption(dst_writer, password, encryption_method, &new_info);

                // several entries can have the name
                if (counter.addBytes(rep_data->size(), entry_name.c_str(), xsink)) {
                    break;
                }
                int32_t add_err = zip_write_data(dst_writer, rep_data, &new_info, xsink);
                if (add_err != MZ_OK) {
                    if (!*xsink) {
                        xsink->raiseException("ZIP-ERROR", "failed to write replacement for '%s': error %d",
                                              entry_name.c_str(), add_err);
                    }
                    break;
                }
                ++replaced_count;
            } else {
                xsink->raiseException("ZIP-ERROR", "replacement for '%s' must be binary data or a hash with 'data' key",
                                      entry_name.c_str());
                break;
            }
        } else {
            // Copy entry as-is (zero-copy)
            int32_t copy_err = zip_copy_entry(dst_writer, src_reader, file_info, counter, xsink);
            if (*xsink) {
                break;
            }
            if (copy_err != MZ_OK) {
                xsink->raiseException("ZIP-ERROR", "failed to copy entry '%s': error %d",
                                      entry_name.c_str(), copy_err);
                break;
            }
            ++copied_count;
        }

        err = mz_zip_reader_goto_next_entry(src_reader);
    }

    // Close both
    int32_t close_err = zip_close_writer(dst_writer);
    mz_zip_reader_close(src_reader);
    mz_zip_reader_delete(&src_reader);

    if (*xsink) {
        return nullptr;
    }

    if (err != MZ_END_OF_LIST && err != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "error iterating archive entries: %d", err);
        return nullptr;
    }

    // the original stays if the new archive is not complete
    if (close_err != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "failed to write the end of the archive: error %d", close_err);
        return nullptr;
    }

    // Replace original with temp
    if (archive.commit(xsink)) {
        return nullptr;
    }

    ReferenceHolder<QoreHashNode> result(new QoreHashNode(autoTypeInfo), xsink);
    result->setKeyValue("success", true, xsink);
    result->setKeyValue("replaced_count", replaced_count, xsink);
    result->setKeyValue("deleted_count", deleted_count, xsink);
    result->setKeyValue("copied_count", copied_count, xsink);
    return result.release();
}

//! Compares an integer of two ZipEntryInfo hashes
static bool zip_same_value(const QoreHashNode* h1, const QoreHashNode* h2, const char* key) {
    return h1->getKeyValue(key).getAsBigInt() == h2->getKeyValue(key).getAsBigInt();
}

//! Fills the buffer with stored data; returns the number of bytes, less than the size only at the end, or an error
static int32_t zip_read_stored(void* zip_handle, std::vector<char>& buf) {
    size_t size = 0;
    while (size < buf.size()) {
        int32_t rc = mz_zip_entry_read(zip_handle, buf.data() + size, (int32_t)(buf.size() - size));
        if (rc < 0) {
            return rc;
        }
        if (!rc) {
            break;
        }
        size += rc;
    }
    return (int32_t)size;
}

bool QoreZipFile::getStoredEntry(size_t entry, std::vector<ZipStoredEntry>& stored, ZipStoredEntry& rv,
        ZipCounter& counter, ExceptionSink* xsink) {
    if (stored.empty()) {
        counter.startPass();
        void* zip_handle = nullptr;
        int32_t err = mz_zip_reader_get_zip_handle(reader, &zip_handle);
        if (err == MZ_OK) {
            err = mz_zip_goto_first_entry(zip_handle);
        }
        while (err == MZ_OK) {
            if (counter.addEntry(xsink)) {
                stored.clear();
                return false;
            }
            mz_zip_file* info = nullptr;
            err = mz_zip_entry_get_info(zip_handle, &info);
            if (err == MZ_OK) {
                ZipStoredEntry e;
                e.position = mz_zip_get_entry(zip_handle);
                e.has_checksum = zip_has_checksum(info);
                stored.push_back(e);
                err = mz_zip_goto_next_entry(zip_handle);
            }
        }
        if (err != MZ_END_OF_LIST) {
            stored.clear();
            raiseMzError(xsink, err, "compare entries", nullptr, nullptr, false);
            return false;
        }
    }
    if (entry >= stored.size()) {
        raiseMzError(xsink, MZ_END_OF_LIST, "compare entries", nullptr, nullptr, false);
        return false;
    }
    rv = stored[entry];
    return true;
}

//! Goes to an entry and opens it to read the data as it is stored
static int32_t zip_open_stored(void* reader, int64_t position, void** zip_handle) {
    int32_t err = mz_zip_reader_get_zip_handle(reader, zip_handle);
    if (err == MZ_OK) {
        err = mz_zip_goto_entry(*zip_handle, position);
    }
    return err == MZ_OK ? mz_zip_entry_read_open(*zip_handle, 1, nullptr) : err;
}

bool QoreZipFile::sameStoredData(QoreZipFile& zip1, int64_t position1, QoreZipFile& zip2, int64_t position2,
        const char* name, ZipCounter& counter, ExceptionSink* xsink) {
    void* h1 = nullptr;
    void* h2 = nullptr;
    int32_t err = zip_open_stored(zip1.reader, position1, &h1);
    if (err == MZ_OK) {
        err = zip_open_stored(zip2.reader, position2, &h2);
        if (err != MZ_OK) {
            mz_zip_entry_close(h1);
        }
    }
    if (err != MZ_OK) {
        raiseMzError(xsink, err, "compare entries", nullptr, nullptr, false);
        return false;
    }
    ON_BLOCK_EXIT(mz_zip_entry_close, h1);
    ON_BLOCK_EXIT(mz_zip_entry_close, h2);

    std::vector<char> b1(64 * 1024), b2(64 * 1024);
    while (true) {
        int32_t rc1 = zip_read_stored(h1, b1);
        int32_t rc2 = rc1 < 0 ? rc1 : zip_read_stored(h2, b2);
        if (rc2 < 0) {
            raiseMzError(xsink, rc2, "compare entries", nullptr, nullptr, false);
            return false;
        }
        if (counter.addBytes((int64)rc1 + rc2, name, xsink)) {
            return false;
        }
        if (rc1 != rc2 || memcmp(b1.data(), b2.data(), rc1)) {
            return false;
        }
        if (!rc1) {
            return true;
        }
    }
}

QoreHashNode* QoreZipFile::diff(const char* archive1, const char* archive2, const ZipLimitValues& limits,
                                 ExceptionSink* xsink) {
    // Check filesystem sandbox
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh) {
        if (!smh->checkFilesystemAccess(archive1, QSEC_READ, xsink)) {
            return nullptr;
        }
        if (!smh->checkFilesystemAccess(archive2, QSEC_READ, xsink)) {
            return nullptr;
        }
    }

    if (qore_check_cancel(xsink, "comparing ZIP archives")) {
        return nullptr;
    }

    // Read entries from both archives
    QoreZipFile zip1(archive1, ZIP_MODE_READ, limits, xsink);
    if (*xsink) {
        return nullptr;
    }
    QoreZipFile zip2(archive2, ZIP_MODE_READ, limits, xsink);
    if (*xsink) {
        return nullptr;
    }
    ZipCounter counter(limits, zip1.archive_size + zip2.archive_size, "comparing ZIP archives");
    ReferenceHolder<QoreListNode> list1(zip1.listEntries(counter, xsink), xsink);
    if (*xsink || !list1) {
        return nullptr;
    }
    ReferenceHolder<QoreListNode> list2(zip2.listEntries(counter, xsink), xsink);
    if (*xsink || !list2) {
        return nullptr;
    }

    // Build maps: name -> (index, crc32) for each archive
    std::unordered_map<std::string, ZipDiffEntryRef> map1, map2;

    for (size_t i = 0; i < list1->size(); ++i) {
        QoreValue ev = list1->retrieveEntry(i);
        if (ev.getType() == NT_HASH) {
            const QoreHashNode* h = ev.get<const QoreHashNode>();
            QoreValue nv = h->getKeyValue("name");
            if (nv.getType() == NT_STRING) {
                QoreStringValueHelper name(nv);
                map1[name->c_str()] = {i, h->getKeyValue("crc32").getAsBigInt()};
            }
        }
    }

    for (size_t i = 0; i < list2->size(); ++i) {
        QoreValue ev = list2->retrieveEntry(i);
        if (ev.getType() == NT_HASH) {
            const QoreHashNode* h = ev.get<const QoreHashNode>();
            QoreValue nv = h->getKeyValue("name");
            if (nv.getType() == NT_STRING) {
                QoreStringValueHelper name(nv);
                map2[name->c_str()] = {i, h->getKeyValue("crc32").getAsBigInt()};
            }
        }
    }

    // Build result lists
    ReferenceHolder<QoreListNode> added(new QoreListNode(hashdeclZipEntryInfo->getTypeInfo(true)), xsink);
    ReferenceHolder<QoreListNode> deleted(new QoreListNode(hashdeclZipEntryInfo->getTypeInfo(true)), xsink);
    ReferenceHolder<QoreListNode> modified(new QoreListNode(autoHashTypeInfo), xsink);
    ReferenceHolder<QoreListNode> unchanged(new QoreListNode(hashdeclZipEntryInfo->getTypeInfo(true)), xsink);

    // what the lists do not have of the entries of both archives; read when the first encrypted entry is compared
    std::vector<ZipStoredEntry> stored1, stored2;

    // Check entries in archive1
    for (auto& p : map1) {
        auto it2 = map2.find(p.first);
        if (it2 == map2.end()) {
            deleted->push(list1->getReferencedEntry(p.second.index), xsink);
            continue;
        }
        const QoreHashNode* h1 = list1->retrieveEntry(p.second.index).get<const QoreHashNode>();
        const QoreHashNode* h2 = list2->retrieveEntry(it2->second.index).get<const QoreHashNode>();
        bool same = zip_same_value(h1, h2, "size");
        ZipStoredEntry e1, e2;
        if (same && (h1->getKeyValue("is_encrypted").getAsBool() || h2->getKeyValue("is_encrypted").getAsBool())
                && (!zip1.getStoredEntry(p.second.index, stored1, e1, counter, xsink)
                    || !zip2.getStoredEntry(it2->second.index, stored2, e2, counter, xsink))) {
            return nullptr;
        }
        if (same && e1.has_checksum && e2.has_checksum) {
            same = p.second.crc32 == it2->second.crc32;
        } else if (same) {
            // only the same stored data shows that they are the same, whatever is in the checksum field
            same = zip_same_value(h1, h2, "encryption_method") && zip_same_value(h1, h2, "compression_method")
                && zip_same_value(h1, h2, "compressed_size")
                && sameStoredData(zip1, e1.position, zip2, e2.position, p.first.c_str(), counter, xsink);
            if (*xsink) {
                return nullptr;
            }
        }
        if (same) {
            unchanged->push(list1->getReferencedEntry(p.second.index), xsink);
        } else {
            ReferenceHolder<QoreHashNode> mod(new QoreHashNode(autoTypeInfo), xsink);
            mod->setKeyValue("old", list1->getReferencedEntry(p.second.index), xsink);
            mod->setKeyValue("new", list2->getReferencedEntry(it2->second.index), xsink);
            modified->push(mod.release(), xsink);
        }
    }

    // Entries only in archive2 = added
    for (auto& p : map2) {
        if (map1.find(p.first) == map1.end()) {
            added->push(list2->getReferencedEntry(p.second.index), xsink);
        }
    }

    // Build result
    int64 added_count = added->size();
    int64 deleted_count = deleted->size();
    int64 modified_count = modified->size();
    int64 unchanged_count = unchanged->size();

    ReferenceHolder<QoreHashNode> result(new QoreHashNode(hashdeclZipDiffResult, xsink), xsink);
    result->setKeyValue("added", added.release(), xsink);
    result->setKeyValue("deleted", deleted.release(), xsink);
    result->setKeyValue("modified", modified.release(), xsink);
    result->setKeyValue("unchanged", unchanged.release(), xsink);
    result->setKeyValue("added_count", added_count, xsink);
    result->setKeyValue("deleted_count", deleted_count, xsink);
    result->setKeyValue("modified_count", modified_count, xsink);
    result->setKeyValue("unchanged_count", unchanged_count, xsink);
    return result.release();
}

QoreHashNode* QoreZipFile::recompress(const char* archive_path, int16_t compression_method,
                                       int16_t compression_level, const char* pwd,
                                       int encryption_method, const ZipLimitValues& limits,
                                       ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(archive_path, QSEC_READ | QSEC_WRITE, xsink)) {
        return nullptr;
    }

    if (qore_check_cancel(xsink, "recompressing ZIP archive")) {
        return nullptr;
    }

    ZipNewArchive archive(archive_path);
    if (archive.create(smh, xsink)) {
        return nullptr;
    }

    // Open source
    void* src_reader = mz_zip_reader_create();
    if (!src_reader) {
        xsink->raiseException("ZIP-ERROR", "failed to create zip reader");
        return nullptr;
    }

    if (pwd && *pwd) {
        mz_zip_reader_set_password(src_reader, pwd);
    }

    int64 archive_size = 0;
    if (zip_open_file(src_reader, archive_path, limits, archive_size, xsink)) {
        return nullptr;
    }

    // Open dest
    void* dst_writer = mz_zip_writer_create();
    if (!dst_writer) {
        mz_zip_reader_close(src_reader);
        mz_zip_reader_delete(&src_reader);
        xsink->raiseException("ZIP-ERROR", "failed to create zip writer");
        return nullptr;
    }

    mz_zip_writer_set_compress_method(dst_writer, compression_method);
    mz_zip_writer_set_compress_level(dst_writer, compression_level);

    std::string pwd_str = (pwd && *pwd) ? pwd : std::string();
    applyEncryption(dst_writer, pwd_str, encryption_method, nullptr);

    int32_t err = mz_zip_writer_open_file(dst_writer, archive.getPath(), 0, 0);
    if (err != MZ_OK) {
        mz_zip_writer_delete(&dst_writer);
        mz_zip_reader_close(src_reader);
        mz_zip_reader_delete(&src_reader);
        xsink->raiseException("ZIP-ERROR", "failed to create temp archive: error %d", err);
        return nullptr;
    }

    int64 entry_count = 0;
    int64 original_size = 0;

    // Iterate and re-encode each entry
    ZipCounter counter(limits, archive_size, "recompressing ZIP archive");
    err = mz_zip_reader_goto_first_entry(src_reader);
    while (err == MZ_OK) {
        if (counter.addEntry(xsink)) {
            break;
        }

        mz_zip_file* file_info = nullptr;
        err = mz_zip_reader_entry_get_info(src_reader, &file_info);
        if (err != MZ_OK) {
            break;
        }

        original_size += file_info->compressed_size;

        std::string entry_name = file_info->filename;
        if (zip_is_dir_name(file_info)) {
            // Copy directory entries as-is
            int32_t copy_err = zip_copy_entry(dst_writer, src_reader, file_info, counter, xsink);
            if (*xsink) {
                break;
            }
            if (copy_err != MZ_OK) {
                xsink->raiseException("ZIP-ERROR", "failed to copy directory '%s': error %d",
                                      entry_name.c_str(), copy_err);
                break;
            }
        } else {
            bool encrypted = file_info->flag & MZ_ZIP_FLAG_ENCRYPTED;
            ZipEntryReader entry(src_reader, !pwd_str.empty(), nullptr);
            int32_t entry_err = entry.open();
            if (entry_err != MZ_OK) {
                raiseMzError(xsink, entry_err, "read", entry_name.c_str(), nullptr, encrypted);
                break;
            }

            // Write with new compression
            mz_zip_file new_info;
            memset(&new_info, 0, sizeof(new_info));
            new_info.filename = entry_name.c_str();
            new_info.compression_method = compression_method;
            new_info.modified_date = file_info->modified_date;
            // the content has this size, or it is refused
            new_info.uncompressed_size = file_info->uncompressed_size;
            new_info.external_fa = file_info->external_fa;
            new_info.version_madeby = file_info->version_madeby;

            if (file_info->comment && file_info->comment_size > 0) {
                new_info.comment = file_info->comment;
                new_info.comment_size = file_info->comment_size;
            }

            // applyEncryption configures writer-level password/aes AND populates the per-entry
            // aes_version/aes_strength when AES is selected. Called once per entry so the fields are
            // set correctly on new_info (minizip-ng's writer uses them when aes=1 on the writer).
            applyEncryption(dst_writer, pwd_str, encryption_method, &new_info);

            int32_t add_err = zip_transfer_data(dst_writer, entry, &new_info, counter, entry_err, xsink);
            if (*xsink) {
                break;
            }
            if (entry_err != MZ_OK) {
                raiseMzError(xsink, entry_err, "read", entry_name.c_str(), nullptr, encrypted);
                break;
            }
            if (add_err != MZ_OK) {
                xsink->raiseException("ZIP-ERROR", "failed to write entry '%s': error %d", entry_name.c_str(), add_err);
                break;
            }
        }

        ++entry_count;
        err = mz_zip_reader_goto_next_entry(src_reader);
    }

    int32_t close_err = zip_close_writer(dst_writer);
    mz_zip_reader_close(src_reader);
    mz_zip_reader_delete(&src_reader);

    if (*xsink) {
        return nullptr;
    }

    if (err != MZ_END_OF_LIST && err != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "error iterating archive entries: %d", err);
        return nullptr;
    }

    // the original stays if the new archive is not complete
    if (close_err != MZ_OK) {
        xsink->raiseException("ZIP-ERROR", "failed to write the end of the archive: error %d", close_err);
        return nullptr;
    }

    // Get new archive size before rename
    struct stat st;
    int64 new_size = 0;
    if (stat(archive.getPath(), &st) == 0) {
        new_size = st.st_size;
    }

    if (archive.commit(xsink)) {
        return nullptr;
    }

    ReferenceHolder<QoreHashNode> result(new QoreHashNode(autoTypeInfo), xsink);
    result->setKeyValue("success", true, xsink);
    result->setKeyValue("entry_count", entry_count, xsink);
    result->setKeyValue("original_size", original_size, xsink);
    result->setKeyValue("new_size", new_size, xsink);
    return result.release();
}

void QoreZipFile::setPassword(const char* pwd) {
    QoreAutoRWWriteLocker lock(rwlock);
    if (pwd) {
        password = pwd;
    } else {
        password.clear();
    }
    if (reader) {
        // the reader must not keep a pointer to the old value
        setReaderPassword(password);
    }
}

QoreStringNode* QoreZipFile::getPath() const {
    if (filepath.empty()) {
        return nullptr;
    }
    return new QoreStringNode(filepath);
}

QoreStringNode* QoreZipFile::getComment(ExceptionSink* xsink) {
    QoreAutoRWReadLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    const char* comment = nullptr;
    int32_t err = mz_zip_reader_get_comment(reader, &comment);
    if (err != MZ_OK || !comment) {
        return nullptr;
    }

    return new QoreStringNode(comment);
}

void QoreZipFile::setComment(const char* comment, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return;
    }

    if (comment) {
        archive_comment = comment;
        mz_zip_writer_set_comment(writer, archive_comment.c_str());
    } else {
        archive_comment.clear();
        mz_zip_writer_set_comment(writer, nullptr);
    }
}

// QoreZipEntry implementation

QoreZipEntry::QoreZipEntry(const std::string& n, int64 s, int64 cs, int64 m, int64 c,
                           int cm, bool dir, bool enc, const std::string& com)
    : name(n), size(s), compressed_size(cs), modified(m), crc32(c),
      compression_method(cm), is_dir(dir), is_encrypted(enc), comment(com) {
}

QoreZipEntry::~QoreZipEntry() {
}

QoreStringNode* QoreZipEntry::getName() const {
    return new QoreStringNode(name);
}

DateTimeNode* QoreZipEntry::getModified() const {
    return DateTimeNode::makeAbsolute(currentTZ(), modified, 0);
}

QoreStringNode* QoreZipEntry::getComment() const {
    if (comment.empty()) {
        return nullptr;
    }
    return new QoreStringNode(comment);
}

QoreObject* QoreZipFile::openInputStream(const char* name, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, false)) {
        return nullptr;
    }

    // the counter is for the whole stream
    ZipCounter counter(getLimits(), archive_size, "reading ZIP archive entry");
    if (!locateEx(name, counter, xsink)) {
        return nullptr;
    }

    if (!password.empty()) {
        mz_zip_reader_set_password(reader, password.c_str());
    }

    // Create the stream - it opens the entry and counts itself as active if that succeeds; if it does not, its destructor
    // does not take the lock
    ReferenceHolder<ZipInputStream> stream(new ZipInputStream(this, name, counter, xsink), xsink);
    if (*xsink) {
        return nullptr;
    }

    return new QoreObject(QC_ZIPINPUTSTREAM, getProgram(), stream.release());
}

QoreObject* QoreZipFile::openOutputStream(const char* name, const QoreHashNode* opts, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(rwlock);

    if (!checkOpenUnlocked(xsink, true)) {
        return nullptr;
    }

    // minizip cannot abandon an opened entry. Only touch the writer on explicit close().
    ReferenceHolder<ZipOutputStream> stream(new ZipOutputStream(this, name, opts), xsink);
    return new QoreObject(QC_ZIPOUTPUTSTREAM, getProgram(), stream.release());
}
