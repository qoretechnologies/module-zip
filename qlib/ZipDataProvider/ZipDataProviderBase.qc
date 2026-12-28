# -*- mode: qore; indent-tabs-mode: nil -*-
#! Qore ZipDataProviderBase class definition

/** ZipDataProviderBase.qc Copyright (C) 2026 Qore Technologies, s.r.o.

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

#! Contains all public definitions in the ZipDataProvider module
public namespace ZipDataProvider {
#! Base class for the data providers in this module; it has the limits for the calls that it makes
/** The limits belong to the provider: whoever creates it sets them, and the requests have no option for them

    @since ZipDataProvider 1.1
*/
public class ZipDataProviderBase inherits AbstractDataProvider {
    public {
        #! Constructor options: the limits for each request; see @ref ziplimits "limits" in the zip module
        const ConstructorOptions = {
            "max_entries": <DataProviderOptionInfo>{
                "display_name": "Max Entries",
                "short_desc": "Limit for each request",
                "type": AbstractDataProviderType::get(IntType),
                "desc": "the greatest number of entries in an archive; default: 250000",
            },
            "max_entry_size": <DataProviderOptionInfo>{
                "display_name": "Max Entry Size",
                "short_desc": "Limit for each request",
                "type": AbstractDataProviderType::get(IntType),
                "desc": "the greatest size in bytes of the content of one entry that is returned in "
                    "memory; default: 1 GiB",
            },
            "max_memory_size": <DataProviderOptionInfo>{
                "display_name": "Max Memory Size",
                "short_desc": "Limit for each request",
                "type": AbstractDataProviderType::get(IntType),
                "desc": "the greatest memory in bytes that a request uses for the content that it "
                    "returns and the information about all entries; default: 1 GiB",
            },
            "max_total_size": <DataProviderOptionInfo>{
                "display_name": "Max Total Size",
                "short_desc": "Limit for each request",
                "type": AbstractDataProviderType::get(IntType),
                "desc": "the greatest number of bytes that a request unpacks or copies in all; default: 64 GiB",
            },
            "max_ratio": <DataProviderOptionInfo>{
                "display_name": "Max Ratio",
                "short_desc": "Limit for each request",
                "type": AbstractDataProviderType::get(IntType),
                "desc": "how many times larger than the archive the data that a request unpacks can be, "
                    "compared from 8 GiB on; default: 200",
            },
        };
    }

    private {
        #! The limits for each request
        ZipLimits limits;
    }

    #! Creates the object from options
    /** @param opts the options; those that are not in @ref ConstructorOptions are ignored

        @throw OPTION-VALUE-ERROR an option has a wrong type
        @throw ZIP-ERROR a limit is less than 1
        @throw PERMISSION-DENIED a limit is higher than the default, and the calling code is restricted from the
        \c PROCESS_CONTROL functional domain, or a sandbox governs it
    */
    constructor(*hash<auto> opts) {
        hash<auto> given += checkOptions("CONSTRUCTOR-OPTION-ERROR", ConstructorOptions,
            opts{keys ConstructorOptions});
        limits = new ZipLimits(cast<hash<ZipLimitOptions>>(given));
    }

    #! Creates the object with the given limits
    constructor(ZipLimits limits) {
        self.limits = limits;
    }

    #! Returns the archive of a request with the limits of this provider; all requests get theirs here
    /** @param mode \c "r", \c "w" or \c "a"
        @param path the path of the archive; without one, it is in memory
        @param data the archive to read if there is no path
        @param recover if a damaged archive is read as far as possible
        @param missing the message if there is no archive to read
    */
    private ZipFile openArchive(string mode, *string path, *binary data, *bool recover, *string missing) {
        if (path.val()) {
            return new ZipFile(path, mode, recover, limits);
        }
        if (mode == "w") {
            return new ZipFile(limits);
        }
        if (data) {
            return new ZipFile(data, recover, limits);
        }
        throw "ZIP-ERROR", missing ?? "there is no path for the archive";
    }
}
}
