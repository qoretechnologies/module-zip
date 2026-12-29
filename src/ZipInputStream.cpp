/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ZipInputStream.cpp ZipInputStream class implementation */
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

#include "ZipInputStream.h"
#include "QoreZipFile.h"

ZipInputStream::ZipInputStream(QoreZipFile* p, const std::string& name, const ZipCounter& counter,
                               ExceptionSink* xsink)
    : parent(p), entry(p->reader, !p->password.empty(), &p->reader_user), entry_name(name), counter(counter),
      entry_open(false), eof(false), peek_byte(-2) {
    // The archive must outlive the stream, also if the ZipFile object is destroyed first
    parent->ref();
    mz_zip_file* info = nullptr;
    int32_t err = mz_zip_reader_entry_get_info(parent->reader, &info);
    if (err == MZ_OK) {
        encrypted = info->flag & MZ_ZIP_FLAG_ENCRYPTED;
        // Open the entry for reading
        err = entry.open();
    }
    if (err != MZ_OK) {
        raiseError(err, "failed to open", xsink);
        return;
    }
    parent->refStream();
    counted = true;
    entry_open = true;
}

ZipInputStream::~ZipInputStream() {
    // a stream that is not counted has closed its entry
    if (counted) {
        QoreAutoRWWriteLocker lock(parent->rwlock);
        finish();
    }
    ExceptionSink xsink;
    parent->deref(&xsink);
}

void ZipInputStream::finish() {
    entry.close();
    if (counted) {
        counted = false;
        // The archive can be closed from here on: the reader must not be used any more
        parent->derefStream();
    }
}

void ZipInputStream::raiseNotOpen(ExceptionSink* xsink) const {
    if (lost) {
        xsink->raiseException("ZIP-STREAM-ERROR", "cannot read entry '%s': another call has used the archive since the "
            "stream was opened, and an archive has only one read position", entry_name.c_str());
    } else {
        xsink->raiseException("ZIP-STREAM-ERROR", "stream is not open");
    }
}

int32_t ZipInputStream::raiseError(int32_t err, const char* what, ExceptionSink* xsink) {
    entry_open = false;
    finish();
    if (QoreZipFile::isPasswordError(err, encrypted)) {
        xsink->raiseException("ZIP-PASSWORD-ERROR", "%s entry '%s': no password, wrong password, or damaged data (minizip error %d)",
            what, entry_name.c_str(), err);
    } else {
        xsink->raiseException("ZIP-STREAM-ERROR", "%s entry '%s': %serror %d", what, entry_name.c_str(),
            err == MZ_CRC_ERROR ? "the data is damaged: " : "", err);
    }
    return -1;
}

int32_t ZipInputStream::readEntry(void* ptr, int64 limit, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker lock(parent->rwlock);
    if (entry.lost()) {
        lost = true;
        entry_open = false;
        finish();
        raiseNotOpen(xsink);
        return -1;
    }
    // in parts, so that a long read can be stopped
    int32_t size = static_cast<int32_t>(std::min<int64>(limit, INT32_MAX));
    int32_t rc = 0;
    do {
        int32_t part = entry.read(static_cast<char*>(ptr) + rc, std::min<int32_t>(size - rc, 1024 * 1024));
        if (part <= 0) {
            rc = part < 0 ? part : rc;
            break;
        }
        if (counter.addBytes(part, entry_name.c_str(), xsink)) {
            entry_open = false;
            finish();
            return -1;
        }
        rc += part;
    } while (rc < size && !entry.complete());
    if (rc > 0 && entry.complete()) {
        // at the end or longer than it should be
        char c;
        int32_t err = entry.read(&c, 1);
        if (err) {
            rc = err;
        } else {
            eof = true;
        }
    } else if (!rc) {
        eof = true;
    }
    if (rc < 0) {
        return raiseError(rc, "error reading", xsink);
    }
    if (eof) {
        finish();
    }
    return rc;
}

int64 ZipInputStream::read(void* ptr, int64 limit, ExceptionSink* xsink) {
    ZipStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return 0;
    }
    char* buf = static_cast<char*>(ptr);
    int64 total_read = 0;

    // First, return any buffered peek byte
    if (peek_byte >= 0 && limit > 0) {
        buf[0] = static_cast<char>(peek_byte);
        peek_byte = -2;
        buf++;
        limit--;
        total_read++;
    }
    if (eof || limit <= 0) {
        return total_read;
    }
    if (!entry_open) {
        raiseNotOpen(xsink);
        return 0;
    }

    int32_t bytes_read = readEntry(buf, limit, xsink);
    return bytes_read < 0 ? 0 : total_read + bytes_read;
}

int64 ZipInputStream::peek(ExceptionSink* xsink) {
    ZipStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -2;
    }
    // Return buffered peek byte if available
    if (peek_byte >= 0) {
        return peek_byte;
    }

    if (eof) {
        return -1;
    }
    if (!entry_open) {
        raiseNotOpen(xsink);
        return -2;
    }

    // Read one byte and buffer it
    uint8_t byte;
    int32_t bytes_read = readEntry(&byte, 1, xsink);
    if (bytes_read < 0) {
        return -2;
    }
    if (!bytes_read) {
        return -1;
    }

    peek_byte = byte;
    return peek_byte;
}
