/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ZipLimits.cpp limits for what is read from archives */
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

#include "ZipLimits.h"

//! The options and the values that they set
static const struct {
    const char* name;
    int64 ZipLimitValues::* value;
} zip_limit_options[] = {
    {"max_entries", &ZipLimitValues::max_entries},
    {"max_entry_size", &ZipLimitValues::max_entry_size},
    {"max_memory_size", &ZipLimitValues::max_memory_size},
    {"max_total_size", &ZipLimitValues::max_total_size},
    {"max_ratio", &ZipLimitValues::max_ratio},
};

int ZipLimitValues::set(const QoreHashNode* options, ExceptionSink* xsink) {
    if (!options) {
        return 0;
    }
    for (const auto& option : zip_limit_options) {
        QoreValue v = options->getKeyValue(option.name);
        if (v.isNothing()) {
            continue;
        }
        int64 value = v.getAsBigInt();
        if (value < 1) {
            xsink->raiseException("ZIP-ERROR", "the limit '%s' must be at least 1; got " QLLD, option.name, value);
            return -1;
        }
        this->*option.value = value;
    }
    return 0;
}

QoreHashNode* ZipLimitValues::get(ExceptionSink* xsink) const {
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(hashdeclZipLimitOptions, xsink), xsink);
    for (const auto& option : zip_limit_options) {
        h->setKeyValue(option.name, this->*option.value, xsink);
    }
    return h.release();
}

//! Returns true if a sandbox governs the calling code, or it is restricted from controlling the process
/** Limits protect the memory and the disk that it shares with others
*/
static bool zip_caller_restricted() {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh) {
        return true;
    }
#ifdef QORE_HAVE_CALLER_AMBIENT_PREDICATES
    // also the code that a host-created object was lent to
    return qore_caller_lent_to_restricts_domain(QDOM_PROCESS);
#else
    return qore_caller_restricts_domain(QDOM_PROCESS);
#endif
}

int ZipLimitValues::checkRaised(const ZipLimitValues& from, ExceptionSink* xsink) const {
    for (const auto& option : zip_limit_options) {
        if (this->*option.value <= from.*option.value) {
            continue;
        }
        if (!zip_caller_restricted()) {
            return 0;
        }
        xsink->raiseException("PERMISSION-DENIED", "the limit '%s' cannot be raised from " QLLD " to " QLLD ": the "
            "calling code (also the code that a host-created object was lent to) is restricted from the "
            "PROCESS_CONTROL functional domain, or a sandbox governs it", option.name, from.*option.value,
            this->*option.value);
        return -1;
    }
    return 0;
}

int ZipCounter::raise(const char* option, int64 allowed, const char* entry, const char* text,
                      ExceptionSink* xsink) const {
    ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
    arg->setKeyValue("limit", new QoreStringNode(option), xsink);
    arg->setKeyValue("allowed", allowed, xsink);
    if (entry) {
        arg->setKeyValue("entry", new QoreStringNode(entry, QCS_UTF8), xsink);
    }
    ReferenceHolder<QoreListNode> paths(new QoreListNode(stringTypeInfo), xsink);
    for (const std::string& path : written) {
        paths->push(new QoreStringNode(path), xsink);
    }
    arg->setKeyValue("written", paths.release(), xsink);

    if (entry) {
        xsink->raiseExceptionArg("ZIP-LIMIT-ERROR", arg.release(), "entry '%s': %s; the limit '%s' is " QLLD,
            entry, text, option, allowed);
    } else {
        xsink->raiseExceptionArg("ZIP-LIMIT-ERROR", arg.release(), "%s; the limit '%s' is " QLLD, text, option,
            allowed);
    }
    return -1;
}

int ZipCounter::addEntry(ExceptionSink* xsink) {
    if (++entries > limits.max_entries) {
        return raise("max_entries", limits.max_entries, nullptr, "the archive has too many entries", xsink);
    }
    return entries % 100 == 1 && qore_check_cancel(xsink, action) ? -1 : 0;
}

int ZipCounter::addPath(const std::string& path, const char* entry, ExceptionSink* xsink) {
    if (++entries > limits.max_entries) {
        return raise("max_entries", limits.max_entries, entry, "the call has too many entries and directories",
            xsink);
    }
    // the path is noted, and is in the exception if there is one
    if (addMemory(PathSize + 2 * (int64)path.size(), entry, xsink)) {
        return -1;
    }
    return entries % 100 == 1 && qore_check_cancel(xsink, action) ? -1 : 0;
}

int ZipCounter::addMemory(int64 size, const char* entry, ExceptionSink* xsink) {
    if (size > limits.max_memory_size - memory) {
        return raise("max_memory_size", limits.max_memory_size, entry, "the call needs too much memory", xsink);
    }
    memory += size;
    return 0;
}

int ZipCounter::addContent(int64 size, const char* entry, ExceptionSink* xsink) {
    if (size > limits.max_entry_size) {
        return raise("max_entry_size", limits.max_entry_size, entry, "the content is too large to be read into memory",
            xsink);
    }
    // a size below 0 is an error of the archive, which the reader finds
    return size > 0 ? addMemory(size, entry, xsink) : 0;
}

int ZipCounter::addBytes(int64 size, const char* entry, ExceptionSink* xsink) {
    if (size > limits.max_total_size - bytes) {
        return raise("max_total_size", limits.max_total_size, entry, "the call reads too much data", xsink);
    }
    bytes += size;
    if (bytes > RatioFrom && (bytes - 1) / limits.max_ratio >= archive_size) {
        return raise("max_ratio", limits.max_ratio, entry, "the archive unpacks to too much data for its size", xsink);
    }
    return addWork(size, xsink);
}

int ZipCounter::addWork(int64 size, ExceptionSink* xsink) {
    unchecked += size;
    if (unchecked < CheckSize) {
        return 0;
    }
    unchecked = 0;
    return checkCancel(xsink);
}
