#include <stdlib.h>
#include <string.h>
#include "../f2core.h"

#define TEST_API __declspec(dllexport)

/* Keep implementation-private F2_VOLUME layout entirely on the C side. */
TEST_API F2_VOLUME *new_volume(void)
{
    return calloc(1, sizeof(F2_VOLUME));
}

TEST_API void delete_volume(F2_VOLUME *volume)
{
    free(volume);
}

TEST_API void inspect_volume(const F2_VOLUME *volume, uint64_t values[6], uint16_t label[32])
{
    values[0] = volume->bytes;
    values[1] = volume->features;
    values[2] = volume->cp_version;
    values[3] = volume->cp_flags;
    values[4] = volume->journal_count;
    values[5] = volume->root.ino;
    memcpy(label, volume->label, sizeof(volume->label));
}

TEST_API uint32_t node_size(void)
{
    return (uint32_t)sizeof(F2_NODE);
}

TEST_API uint32_t entry_size(void)
{
    return (uint32_t)sizeof(F2_ENTRY);
}
