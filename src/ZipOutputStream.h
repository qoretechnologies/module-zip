/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ZipOutputStream.h ZipOutputStream class header */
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

#ifndef _QORE_ZIP_ZIPOUTPUTSTREAM_H
#define _QORE_ZIP_ZIPOUTPUTSTREAM_H

#include "zip-module.h"
#include "ZipStreamCall.h"
#include <qore/OutputStream.h>

#include <string>

// Forward declaration
class QoreZipFile;

//! ZipOutputStream - OutputStream for writing a single entry to a ZIP archive
/** @note An instance can be used by one call at a time; write() and close() refuse a second one while one is running.
*/
class ZipOutputStream : public OutputStream {
public:
    //! Buffers a new entry without opening it in minizip until close()
    DLLLOCAL ZipOutputStream(QoreZipFile* parent, const char* name, const QoreHashNode* opts);

    //! Destructor
    DLLLOCAL virtual ~ZipOutputStream();

    //! Returns the name of the class
    DLLLOCAL virtual const char* getName() override {
        return "ZipOutputStream";
    }

    //! Returns true if the stream has been closed
    DLLLOCAL virtual bool isClosed() override {
        return closed;
    }

    //! Closes the stream
    /** @param xsink exception sink
    */
    DLLLOCAL virtual void close(ExceptionSink* xsink) override;

    //! Writes bytes to the output stream
    /** @param ptr the source buffer
        @param count the number of bytes to write
        @param xsink exception sink
    */
    DLLLOCAL virtual void write(const void* ptr, int64 count, ExceptionSink* xsink) override;

private:
    QoreZipFile* parent;
    std::string entry_name;
    SimpleRefHolder<BinaryNode> buffer;
    QoreHashNode* options;
    //! set at the end of close(); read without the mark by isClosed()
    std::atomic<bool> closed{false};
    std::atomic<bool> in_use{false};

    //! Ends the stream's use of the archive
    DLLLOCAL void finish();
};

#endif // _QORE_ZIP_ZIPOUTPUTSTREAM_H
