/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ZipLimits.h limits for what is read from archives */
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

#ifndef _QORE_ZIP_ZIPLIMITS_H
#define _QORE_ZIP_ZIPLIMITS_H

#include "zip-module.h"

#include <string>
#include <vector>

//! What one call can read from an archive; the text of each value is in Qore::Zip::ZipLimitOptions
struct ZipLimitValues {
    int64 max_entries = 250000;
    int64 max_entry_size = 1024LL * 1024 * 1024;
    int64 max_memory_size = 1024LL * 1024 * 1024;
    int64 max_total_size = 64LL * 1024 * 1024 * 1024;
    int64 max_ratio = 200;

    //! Takes the values that are set in a ZipLimitOptions hash
    /** @return 0 for OK, -1 for an exception
    */
    DLLLOCAL int set(const QoreHashNode* options, ExceptionSink* xsink);

    //! Returns a ZipLimitOptions hash
    DLLLOCAL QoreHashNode* get(ExceptionSink* xsink) const;

    //! Refuses values that are higher than others if the calling code is restricted
    /** @return 0 for OK, -1 for an exception
    */
    DLLLOCAL int checkRaised(const ZipLimitValues& from, ExceptionSink* xsink) const;
};

//! ZipLimits - private data class for the ZipLimits Qore class; it does not change
class QoreZipLimits : public AbstractPrivateData {
public:
    DLLLOCAL explicit QoreZipLimits(const ZipLimitValues& values) : values(values) {
    }

    const ZipLimitValues values;

protected:
    DLLLOCAL virtual ~QoreZipLimits() {
    }
};

//! Counts what one call reads from archives, and ends it when a limit is reached or the call is cancelled
/** All methods with an ExceptionSink argument return 0 for OK, and -1 for an exception.
*/
class ZipCounter {
public:
    /** @param limits the limits
        @param archive_size the size of the archive in bytes
        @param action what is done, for the message if the call is cancelled
    */
    DLLLOCAL ZipCounter(const ZipLimitValues& limits, int64 archive_size, const char* action)
        : limits(limits), archive_size(archive_size), action(action) {
    }

    //! Starts to go through the entries again
    DLLLOCAL void startPass() {
        entries = 0;
    }

    //! Counts an entry of the current pass
    DLLLOCAL int addEntry(ExceptionSink* xsink);

    //! Counts a directory that will be made, or what is found below a path to add, and its path, which is kept
    DLLLOCAL int addPath(const std::string& path, const char* entry, ExceptionSink* xsink);

    //! Counts memory that is kept until the end of the call
    DLLLOCAL int addMemory(int64 size, const char* entry, ExceptionSink* xsink);

    //! Counts the content of an entry that is returned in memory, before it is read
    /** @param size the size that the archive gives for it; ZipEntryReader reads no more than that
    */
    DLLLOCAL int addContent(int64 size, const char* entry, ExceptionSink* xsink);

    //! Counts bytes that were unpacked or copied
    DLLLOCAL int addBytes(int64 size, const char* entry, ExceptionSink* xsink);

    //! Counts bytes that were read and that addBytes() has counted already, to end the call if it is cancelled
    DLLLOCAL int addWork(int64 size, ExceptionSink* xsink);

    //! Ends the call if it is cancelled
    DLLLOCAL int checkCancel(ExceptionSink* xsink) const {
        return qore_check_cancel(xsink, action) ? -1 : 0;
    }

    //! Notes a file, directory or link that was made and stays there also if the call ends with an error
    DLLLOCAL void addWritten(const std::string& path) {
        written.push_back(path);
    }

    //! The memory for an item in the lists and maps of a call, without its texts
    static constexpr int64 PathSize = 128;

private:
    //! The unpacked size is compared with the size of the archive only above this number of bytes
    static constexpr int64 RatioFrom = 8LL * 1024 * 1024 * 1024;

    //! The number of bytes after which it is checked again if the call was cancelled
    static constexpr int64 CheckSize = 1024 * 1024;

    const ZipLimitValues limits;
    const int64 archive_size;
    const char* action;
    int64 entries = 0;
    int64 memory = 0;
    int64 bytes = 0;
    int64 unchecked = 0;
    std::vector<std::string> written;

    //! Raises ZIP-LIMIT-ERROR
    /** @param option the name of the option
        @param allowed its value
        @param entry the name of the entry, or nullptr
        @param text what has reached the limit
    */
    DLLLOCAL int raise(const char* option, int64 allowed, const char* entry, const char* text,
                       ExceptionSink* xsink) const;
};

#endif // _QORE_ZIP_ZIPLIMITS_H
