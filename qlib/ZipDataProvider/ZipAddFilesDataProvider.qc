# -*- mode: qore; indent-tabs-mode: nil -*-
#! Qore ZipAddFilesDataProvider class definition

/** ZipAddFilesDataProvider.qc Copyright (C) 2026 Qore Technologies, s.r.o.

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
#! Add files data provider
/** The files are added one after the other. If one of them cannot be added, the action raises an exception; the archive
    then has the files before that one, and nothing of that one
*/
public class ZipAddFilesDataProvider inherits ZipDataProviderBase {
    public {
        #! Provider info
        const ProviderInfo = <DataProviderInfo>{
            "name": "add",
            "desc": "Add files to an existing ZIP archive",
            "type": "ZipAddFilesDataProvider",
            "constructor_options": ZipDataProviderBase::ConstructorOptions,
            "supports_request": True,
        };

        #! Request type
        static ZipAddFilesRequestDataType RequestType();

        #! Response type
        static ZipAddFilesResponseDataType ResponseType();
    }

    constructor(*hash<auto> opts) : ZipDataProviderBase(opts) {
    }

    #! Creates the object with the given limits
    constructor(ZipLimits limits) : ZipDataProviderBase(limits) {
    }

    string getName() {
        return ProviderInfo.name;
    }

    private hash<DataProviderInfo> getStaticInfoImpl() {
        return ProviderInfo;
    }

    private *AbstractDataProviderType getRequestTypeImpl() {
        return RequestType;
    }

    private *AbstractDataProviderType getResponseTypeImpl() {
        return ResponseType;
    }

    private auto doRequestImpl(auto req, *hash<auto> request_options) {
        hash<auto> request = req;
        # the paths and locations in the request are the caller's input, also for the code that a host-created
        # provider was lent to: refused before anything is read or written if that code is restricted (issue #7)
        zip_check_caller_path("archive_path", request.archive_path);
        zip_check_caller_entry_paths("entries", request.entries);
        @debug(log(LoggerLevel::DEBUG, "doRequestImpl: adding %d entries to %y", request.entries.size(),
            request.archive_path));

        ZipFile zip = openArchive("a", request.archive_path);

        int entries_added = 0;
        foreach hash<auto> entry in (request.entries) {
            hash<ZipAddOptions> add_opts();
            if (request.password) {
                add_opts.password = request.password;
            }
            if (request.encryption_method) {
                add_opts.encryption_method = request.encryption_method;
            }

            if (entry.data) {
                zip.add(entry.name, entry.data, add_opts);
            } else if (entry.path) {
                zip.addFile(entry.name ?? basename(entry.path), entry.path, add_opts);
            }
            ++entries_added;
        }

        zip.close();

        return {
            "success": True,
            "entries_added": entries_added,
        };
    }
}
}
