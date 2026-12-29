/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ZipOutputStream.cpp ZipOutputStream class implementation */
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

#include "ZipOutputStream.h"
#include "QoreZipFile.h"

#include <qore/ScopeGuard.h>

ZipOutputStream::ZipOutputStream(QoreZipFile* p, const char* name, const QoreHashNode* opts)
    : parent(p), entry_name(name), buffer(new BinaryNode()),
      options(opts ? static_cast<QoreHashNode*>(opts->refSelf()) : nullptr) {
    parent->ref();
    parent->refStream();
}

ZipOutputStream::~ZipOutputStream() {
    ExceptionSink xsink;
    if (options) {
        options->deref(&xsink);
    }
    if (!closed) {
        parent->derefStream();
    }
    parent->deref(&xsink);
}

void ZipOutputStream::finish() {
    parent->derefStream();
    closed = true;
}

void ZipOutputStream::close(ExceptionSink* xsink) {
    ZipStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return;
    }
    if (!closed) {
        // The stream is finished in any case, also if the entry cannot be added
        ON_BLOCK_EXIT_OBJ(*this, &ZipOutputStream::finish);
        parent->add(entry_name.c_str(), *buffer, options, xsink);
    }
}

void ZipOutputStream::write(const void* ptr, int64 count, ExceptionSink* xsink) {
    ZipStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return;
    }
    if (closed) {
        xsink->raiseException("ZIP-STREAM-ERROR", "stream is closed");
        return;
    }
    if (count > 0 && static_cast<uint64_t>(count) <= SIZE_MAX - buffer->size()
            && parent->checkMemory(buffer->size() + count, xsink)) {
        finish();
        return;
    }
    if (count > 0 && (static_cast<uint64_t>(count) > SIZE_MAX - buffer->size()
            || buffer->writeTo(buffer->size(), ptr, count))) {
        finish();
        xsink->raiseException("ZIP-STREAM-ERROR", "cannot buffer the entry");
    }
}
