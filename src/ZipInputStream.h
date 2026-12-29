/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ZipInputStream.h ZipInputStream class header */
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

#ifndef _QORE_ZIP_ZIPINPUTSTREAM_H
#define _QORE_ZIP_ZIPINPUTSTREAM_H

#include "QoreZipFile.h"
#include "ZipStreamCall.h"
#include <qore/InputStream.h>

#include <string>

//! ZipInputStream - InputStream for reading a single entry from a ZIP archive
/** @note An instance can be used by one call at a time; read() and peek() refuse a second one while one is running.
*/
class ZipInputStream : public InputStream {
public:
    //! Constructor - opens the current entry of the archive's reader
    /** Must be called with the write lock of the archive held

        @param parent the archive
        @param entry_name the name of the entry being read
        @param counter counts what the stream reads
        @param xsink exception sink
    */
    DLLLOCAL ZipInputStream(QoreZipFile* parent, const std::string& entry_name, const ZipCounter& counter,
                            ExceptionSink* xsink);

    //! Destructor
    DLLLOCAL virtual ~ZipInputStream();

    //! Returns the name of the class
    DLLLOCAL virtual const char* getName() override {
        return "ZipInputStream";
    }

    //! Reads up to limit bytes from the input stream
    /** @param ptr the destination buffer to read data into
        @param limit the maximum number of bytes to read
        @param xsink exception sink
        @return the number of bytes read, 0 indicates end of stream
    */
    DLLLOCAL virtual int64 read(void* ptr, int64 limit, ExceptionSink* xsink) override;

    //! Peeks the next byte from the input stream
    /** @param xsink exception sink
        @return the next byte available, -1 indicates end of stream
    */
    DLLLOCAL virtual int64 peek(ExceptionSink* xsink) override;

private:
    QoreZipFile* parent;    //!< parent archive; the stream holds a reference
    ZipEntryReader entry;   //!< the entry being read
    std::string entry_name; //!< name of the entry being read
    ZipCounter counter;     //!< the limits, and what was read so far
    bool encrypted = false; //!< true if the entry is encrypted
    bool entry_open;        //!< true if the entry can be read
    bool lost = false;      //!< true if the stream ended because another call used the archive's reader
    bool counted = false;   //!< true if the stream is counted as active in the archive
    bool eof;               //!< true if the end of the entry was reached; the last byte can still be in peek_byte
    int peek_byte;          //!< buffered peek byte, -2 if none
    std::atomic<bool> in_use{false};    //!< true while a call is running

    //! Reads from the entry with the lock of the archive
    /** The content is checked with its last bytes, so that these are given out only if it is right
    */
    DLLLOCAL int32_t readEntry(void* ptr, int64 limit, ExceptionSink* xsink);

    //! Raises an exception and finishes the stream; must be called with the lock of the archive held
    DLLLOCAL int32_t raiseError(int32_t err, const char* what, ExceptionSink* xsink);

    //! Raises the exception for a stream that ended with an error before
    DLLLOCAL void raiseNotOpen(ExceptionSink* xsink) const;

    //! Closes the entry and ends the stream's use of the archive; has no effect if this was already done
    /** Must be called with the lock of the archive held
    */
    DLLLOCAL void finish();
};

#endif // _QORE_ZIP_ZIPINPUTSTREAM_H
