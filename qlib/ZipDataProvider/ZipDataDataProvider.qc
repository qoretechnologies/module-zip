# -*- mode: qore; indent-tabs-mode: nil -*-
#! Qore ZipDataDataProvider class definition

/** ZipDataDataProvider.qc Copyright (C) 2026 Qore Technologies, s.r.o.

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
#! Data operations provider
public class ZipDataDataProvider inherits ZipDataProviderBase {
    public {
        const ProviderInfo = <DataProviderInfo>{
            "name": "data",
            "desc": "ZIP data operations",
            "type": "ZipDataDataProvider",
            "constructor_options": ZipDataProviderBase::ConstructorOptions,
            "supports_children": True,
        };
    }

    constructor(*hash<auto> opts) : ZipDataProviderBase(opts) {
    }

    #! Creates the object with the given limits
    constructor(ZipLimits limits) : ZipDataProviderBase(limits) {
    }

    string getName() {
        return ProviderInfo.name;
    }

    private *list<string> getChildProviderNamesImpl() {
        return ("compress", "decompress");
    }

    private *AbstractDataProvider getChildProviderImpl(string name) {
        switch (name) {
            case "compress":
                return new ZipCompressDataDataProvider(limits);
            case "decompress":
                return new ZipDecompressDataDataProvider(limits);
        }
        return NOTHING;
    }

    private hash<DataProviderInfo> getStaticInfoImpl() {
        return ProviderInfo;
    }
}
}
