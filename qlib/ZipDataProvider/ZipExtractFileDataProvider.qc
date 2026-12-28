# -*- mode: qore; indent-tabs-mode: nil -*-
#! Qore ZipExtractFileDataProvider class definition

/** ZipExtractFileDataProvider.qc Copyright (C) 2026 Qore Technologies, s.r.o.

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
#! Extract file data provider
public class ZipExtractFileDataProvider inherits ZipDataProviderBase {
    public {
        #! Provider info
        const ProviderInfo = <DataProviderInfo>{
            "name": "extract",
            "desc": "Extract a single file from a ZIP archive",
            "type": "ZipExtractFileDataProvider",
            "constructor_options": ZipDataProviderBase::ConstructorOptions,
            "supports_request": True,
        };

        #! Request type
        static ZipExtractFileRequestDataType RequestType();

        #! Response type
        static ZipExtractFileResponseDataType ResponseType();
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
        zip_check_caller_location("archive_location", request.archive_location);
        zip_check_caller_path("output_path", request.output_path);
        zip_check_caller_location("output_location", request.output_location);
        @debug(log(LoggerLevel::DEBUG, "doRequestImpl: extracting entry %y", request.entry_name));

        *binary archive_data = request.archive_data;
        if (!archive_data && request.archive_location) {
            archive_data = FileLocationHandler::getBinaryFileFromLocation(request.archive_location);
        }

        ZipFile zip;
        if (request.archive_path) {
            zip = new ZipFile(request.archive_path, "r", request.recover, limits);
        } else if (archive_data) {
            zip = new ZipFile(archive_data, request.recover, limits);
        } else {
            throw "ZIP-ERROR", "one of 'archive_path', 'archive_data', or 'archive_location' must be provided";
        }

        binary data = zip.read(request.entry_name);
        zip.close();

        hash<auto> response = {
            "success": True,
            "entry_name": request.entry_name,
            "size": data.size(),
        };

        if (request.output_path) {
            File f();
            f.open2(request.output_path, O_CREAT | O_WRONLY | O_TRUNC);
            f.write(data);
            response.output_path = request.output_path;
        } else if (request.output_location) {
            FileLocationHandler::writeFileToLocation(request.output_location, data);
            response.output_location = request.output_location;
        } else {
            response.data = data;
        }

        return response;
    }
}
}
