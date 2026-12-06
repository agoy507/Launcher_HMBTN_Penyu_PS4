#include "port_base/penyu_disc.h"

#include <limits.h>
#include <string.h>

enum {
    IMAGE_SECTOR_BYTES = 2352,
    RAW_OFFSET = 12,
    MODE2_DATA_OFFSET = 24,
    ISO_PVD_LBA = 16,
    ISO_ROOT_OFFSET = 156,
    ISO_RECORD_MINIMUM = 34,
    ISO_DIRECTORY = 2,
    ISO_MULTI_EXTENT = 128,
    ASSET_NAME_MAX = 95,
    ASSET_PATH_CAPACITY = 512,
};

static bool read_file_bytes(FILE *file, uint64_t offset, uint8_t *destination, size_t bytes)
{
    return offset <= LONG_MAX && fseek(file, (long)offset, SEEK_SET) == 0 &&
           fread(destination, 1, bytes, file) == bytes;
}

static bool read_bytes(PenyuDisc *disc, uint64_t lba, unsigned start,
                       uint8_t *destination, size_t bytes)
{
    if (lba >= disc->sectors)
        return false;

    const uint64_t offset = lba * IMAGE_SECTOR_BYTES + start;
    return read_file_bytes(disc->image, offset, destination, bytes);
}

static bool read_iso_sector(PenyuDisc *disc, uint64_t lba, uint8_t *sector)
{
    static const uint8_t sync[] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    return read_bytes(disc, lba, 0, sector, IMAGE_SECTOR_BYTES) &&
           memcmp(sector, sync, sizeof sync) == 0 && sector[15] == 2 &&
           (sector[18] & 0x20u) == 0 && memcmp(sector + 16, sector + 20, 4) == 0;
}

static bool iso_u32(const uint8_t *bytes, uint32_t *value)
{
    uint32_t number = 0;
    for (unsigned index = 0; index < 4; ++index) {
        if (bytes[index] != bytes[7 - index])
            return false;
        number |= (uint32_t)bytes[index] << (index * 8);
    }
    *value = number;
    return true;
}

static bool decode_entry(const PenyuDisc *disc, const uint8_t *record, PenyuDiscEntry *entry)
{
    if (record[1] != 0 || record[26] != 0 || record[27] != 0 || (record[25] & ISO_MULTI_EXTENT) != 0 ||
        !iso_u32(record + 2, &entry->lba) || !iso_u32(record + 10, &entry->size))
        return false;

    const uint64_t sector_count = ((uint64_t)entry->size + PENYU_DISC_USER_BYTES - 1) / PENYU_DISC_USER_BYTES;
    return (uint64_t)entry->lba + sector_count <= disc->sectors;
}

bool penyu_disc_open(PenyuDisc *disc, FILE *image)
{
    if (!disc || !image || fseek(image, 0, SEEK_END) != 0)
        return false;

    const long length = ftell(image);
    if (length <= 0 || length % IMAGE_SECTOR_BYTES != 0 || (uint64_t)length / IMAGE_SECTOR_BYTES > UINT32_MAX)
        return false;

    PenyuDisc candidate = { .image = image, .sectors = (uint32_t)(length / IMAGE_SECTOR_BYTES) };
    uint8_t sector[IMAGE_SECTOR_BYTES];
    if (!read_iso_sector(&candidate, ISO_PVD_LBA, sector))
        return false;

    const uint8_t *pvd = sector + MODE2_DATA_OFFSET;
    const uint8_t *root = pvd + ISO_ROOT_OFFSET;
    if (memcmp(pvd, "\x01" "CD001" "\x01", 7) != 0 ||
        memcmp(pvd + 128, (const uint8_t[]){ 0, 8, 8, 0 }, 4) != 0 ||
        root[0] < ISO_RECORD_MINIMUM || (root[25] & ISO_DIRECTORY) == 0 ||
        !decode_entry(&candidate, root, &candidate.root) || candidate.root.size == 0)
        return false;

    *disc = candidate;
    return true;
}

static uint8_t ascii_upper(uint8_t byte)
{
    return byte >= 'a' && byte <= 'z' ? (uint8_t)(byte - 'a' + 'A') : byte;
}

static bool iso_name_equal(const uint8_t *name, size_t name_length, const char *path, size_t path_length)
{
    const uint8_t *name_version = memchr(name, ';', name_length);
    const char *path_version = memchr(path, ';', path_length);
    if (name_version && !path_version)
        name_length = (size_t)(name_version - name);
    if (path_version && !name_version)
        path_length = (size_t)(path_version - path);

    if (name_length != path_length)
        return false;

    for (size_t index = 0; index < name_length; ++index) {
        if (ascii_upper(name[index]) != ascii_upper((uint8_t)path[index]))
            return false;
    }
    return true;
}

static bool find_in_directory(PenyuDisc *disc, PenyuDiscEntry directory, const char *name,
                              size_t name_length, bool require_directory, PenyuDiscEntry *entry)
{
    uint8_t sector[IMAGE_SECTOR_BYTES];
    for (uint32_t sector_index = 0; directory.size != 0; ++sector_index) {
        if (!read_iso_sector(disc, (uint64_t)directory.lba + sector_index, sector))
            return false;

        const uint8_t *payload = sector + MODE2_DATA_OFFSET;
        const size_t usable = directory.size < PENYU_DISC_USER_BYTES ? directory.size : PENYU_DISC_USER_BYTES;
        for (size_t offset = 0; offset < usable && payload[offset] != 0; offset += payload[offset]) {
            const uint8_t *record = payload + offset;
            if (record[0] < ISO_RECORD_MINIMUM || record[0] > usable - offset || record[32] > record[0] - 33)
                return false;
            if (require_directory && (record[25] & ISO_DIRECTORY) == 0)
                continue;
            if (iso_name_equal(record + 33, record[32], name, name_length))
                return decode_entry(disc, record, entry);
        }
        directory.size -= (uint32_t)usable;
    }
    return false;
}

static bool separator(char byte)
{
    return byte == '/' || byte == '\\';
}

static bool asset_name_equal(const char *name, const char *path)
{
    while (separator(*path))
        ++path;
    while (*name && *path && *path != ';') {
        const uint8_t byte = *path == '\\' ? '/' : (uint8_t)*path;
        if (ascii_upper((uint8_t)*name) != ascii_upper(byte))
            return false;
        ++name;
        ++path;
    }
    return *name == '\0' && (*path == '\0' || *path == ';');
}

static bool valid_asset_path(const char *path)
{
    if (!path)
        return false;
    const char *component = path;
    for (size_t index = 0; index <= ASSET_NAME_MAX; ++index) {
        const char *current = path + index;
        const uint8_t byte = ascii_upper((uint8_t)*current);
        if (byte == '/' || byte == 0) {
            const size_t length = (size_t)(current - component);
            if (length == 0 || (length == 1 && component[0] == '.') ||
                (length == 2 && component[0] == '.' && component[1] == '.'))
                return false;
            if (byte == 0)
                return true;
            component = current + 1;
        } else if ((byte < 'A' || byte > 'Z') && (byte < '0' || byte > '9') &&
                   byte != '.' && byte != '_' && byte != '-') {
            return false;
        }
    }
    return false;
}

static bool valid_asset_extent(const PenyuDisc *disc, const PenyuDiscAsset *asset)
{
    const uint64_t start = asset->entry.lba;
    const uint64_t end = start + asset->sector_count;
    const uint64_t sector_count = ((uint64_t)asset->entry.size + PENYU_DISC_USER_BYTES - 1) /
                                  PENYU_DISC_USER_BYTES;
    if (!valid_asset_path(asset->path) || asset->sector_count == 0 ||
        asset->sector_count != sector_count || end > UINT32_MAX ||
        (asset->sector_size != PENYU_DISC_USER_BYTES && asset->sector_size != IMAGE_SECTOR_BYTES))
        return false;

    for (size_t index = 0; index < disc->asset_count; ++index) {
        const PenyuDiscAsset *other = &disc->assets[index];
        const uint64_t other_start = other->entry.lba;
        if ((start < other_start + other->sector_count && other_start < end) ||
            asset_name_equal(other->path, asset->path))
            return false;
    }
    return true;
}

static bool open_asset(PenyuDisc *disc, const char *directory, const PenyuDiscAsset *asset)
{
    if (!valid_asset_extent(disc, asset))
        return false;
    char path[ASSET_PATH_CAPACITY];
    const int written = snprintf(path, sizeof path, "%s/%s", directory, asset->path);
    if (written < 0 || (size_t)written >= sizeof path)
        return false;
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;

    const uint64_t padded_size = (uint64_t)asset->sector_count * asset->sector_size;
    const long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    const uint64_t size = length < 0 ? 0 : (uint64_t)length;
    if (size != padded_size &&
        (asset->sector_size != PENYU_DISC_USER_BYTES || size != asset->entry.size)) {
        fclose(file);
        return false;
    }
    disc->asset_files[disc->asset_count] = file;
    disc->asset_file_sizes[disc->asset_count] = size;
    ++disc->asset_count;
    const uint32_t end = asset->entry.lba + asset->sector_count;
    if (end > disc->sectors)
        disc->sectors = end;
    return true;
}

bool penyu_disc_open_assets(PenyuDisc *disc, const char *directory,
                           const PenyuDiscAsset *assets, size_t asset_count)
{
    if (!disc || !directory || !*directory || !assets ||
        asset_count == 0 || asset_count > PENYU_DISC_MAX_ASSETS)
        return false;
    PenyuDisc candidate = { .assets = assets };
    for (size_t index = 0; index < asset_count; ++index) {
        if (!open_asset(&candidate, directory, &assets[index])) {
            penyu_disc_close_assets(&candidate);
            return false;
        }
    }
    *disc = candidate;
    return true;
}

void penyu_disc_close_assets(PenyuDisc *disc)
{
    if (!disc || disc->asset_count == 0)
        return;
    for (size_t index = 0; index < disc->asset_count; ++index)
        fclose(disc->asset_files[index]);
    *disc = (PenyuDisc){0};
}

static bool find_asset(const PenyuDisc *disc, const char *path, PenyuDiscEntry *result)
{
    for (size_t index = 0; index < disc->asset_count; ++index) {
        if (asset_name_equal(disc->assets[index].path, path)) {
            *result = disc->assets[index].entry;
            return true;
        }
    }
    return false;
}

bool penyu_disc_find(PenyuDisc *disc, const char *path, PenyuDiscEntry *result)
{
    if (!disc || !path || !result)
        return false;
    if (disc->asset_count)
        return find_asset(disc, path, result);
    if (!disc->image)
        return false;

    PenyuDiscEntry entry = disc->root;
    while (separator(*path))
        ++path;

    while (*path != '\0') {
        const char *start = path;
        while (*path != '\0' && !separator(*path))
            ++path;
        const size_t length = (size_t)(path - start);
        while (separator(*path))
            ++path;
        if (!find_in_directory(disc, entry, start, length, *path != '\0', &entry))
            return false;
    }

    *result = entry;
    return true;
}

static bool read_asset_sector(PenyuDisc *disc, uint64_t lba, bool raw, uint8_t *destination)
{
    if (lba >= disc->sectors)
        return false;

    const size_t bytes = raw ? PENYU_DISC_RAW_BYTES : PENYU_DISC_USER_BYTES;
    for (size_t index = 0; index < disc->asset_count; ++index) {
        const PenyuDiscAsset *asset = &disc->assets[index];
        if (lba < asset->entry.lba || lba - asset->entry.lba >= asset->sector_count)
            continue;

        const uint64_t offset = (lba - asset->entry.lba) * asset->sector_size;
        FILE *file = disc->asset_files[index];
        if (asset->sector_size == IMAGE_SECTOR_BYTES)
            return read_file_bytes(file, offset + (raw ? RAW_OFFSET : MODE2_DATA_OFFSET), destination, bytes);

        const uint64_t remaining = disc->asset_file_sizes[index] - offset;
        const size_t payload = remaining < PENYU_DISC_USER_BYTES ? (size_t)remaining : PENYU_DISC_USER_BYTES;
        if (raw || payload != bytes)
            memset(destination, 0, bytes);
        return read_file_bytes(file, offset, destination + (raw ? RAW_OFFSET : 0), payload);
    }

    memset(destination, 0, bytes);
    return true;
}

bool penyu_disc_read(PenyuDisc *disc, uint32_t lba, uint32_t count, bool raw,
                     uint8_t *destination, size_t destination_size)
{
    const size_t bytes = raw ? PENYU_DISC_RAW_BYTES : PENYU_DISC_USER_BYTES;
    if (!disc || (!disc->image && !disc->asset_count) || !destination || count > destination_size / bytes)
        return false;

    bool complete = true;
    for (uint32_t index = 0; index < count; ++index) {
        const uint64_t sector = (uint64_t)lba + index;
        const bool read = disc->asset_count ? read_asset_sector(disc, sector, raw, destination) :
                          read_bytes(disc, sector, raw ? RAW_OFFSET : MODE2_DATA_OFFSET, destination, bytes);
        if (!read) {
            memset(destination, 0, bytes);
            complete = false;
        }
        destination += bytes;
    }
    return complete;
}
