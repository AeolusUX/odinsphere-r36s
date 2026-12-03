// SPDX-License-Identifier: GPL-3.0-or-later
#include "etc2_cache.h"

#include <cstdio>
#include <cstdlib>
#include <unistd.h>

namespace dcgxm {

bool etc2_write_file(const std::string &path, const void *header, size_t header_size,
                     const void *data, size_t size) {
    std::string temp = path + ".tmp.XXXXXX";
    const int fd = mkstemp(temp.data());
    if (fd < 0)
        return false;
    bool ok = false;
    if (FILE *file = fdopen(fd, "wb")) {
        ok = (!header_size || std::fwrite(header, 1, header_size, file) == header_size) &&
            std::fwrite(data, 1, size, file) == size;
        if (std::fclose(file) != 0)
            ok = false;
    } else {
        close(fd);
    }
    if (ok && std::rename(temp.c_str(), path.c_str()) == 0)
        return true;
    std::remove(temp.c_str());
    return false;
}

} // namespace dcgxm
