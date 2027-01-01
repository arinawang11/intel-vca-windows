/*
 * Show the GUID vca_tap.c derives for a set of adapter names.
 *
 * WintunCreateAdapter() looks an adapter up by GUID and only accepts a new
 * name on a GUID that is free; reusing an existing GUID with a different name
 * fails with ERROR_ALREADY_EXISTS.  Printing the values makes a collision
 * visible without having to start the backend and read its error.
 */
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef struct guid_parts {
    unsigned long Data1;
    unsigned short Data2;
    unsigned short Data3;
    unsigned char Data4[8];
} guid_parts;

static void
derive(const wchar_t *name, guid_parts *g)
{
    static const guid_parts vca_ns = {
        0x9d3e5f21, 0x6b47, 0x4c8e,
        { 0xa1, 0x52, 0x37, 0x0c, 0x9e, 0x64, 0xb8, 0x16 }
    };
    unsigned int h = 2166136261u;
    const wchar_t *n = name;
    int i;

    while (*n != L'\0') {
        h = (h ^ (unsigned int)(*n & 0xFF)) * 16777619u;
        h = (h ^ (unsigned int)((*n >> 8) & 0xFF)) * 16777619u;
        n++;
    }
    *g = vca_ns;
    g->Data1 ^= h;
    g->Data2 ^= (unsigned short)(h >> 16);
    g->Data3 ^= (unsigned short)h;
    for (i = 0; i < 8; i++) {
        g->Data4[i] ^= (unsigned char)(h >> (i * 4));
    }
    g->Data3 = (unsigned short)((g->Data3 & 0x0FFF) | 0x4000);
    g->Data4[0] = (unsigned char)((g->Data4[0] & 0x3F) | 0x80);
}

static void
show(const wchar_t *name)
{
    guid_parts g;

    derive(name, &g);
    printf("%-16ls {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}\n",
           name, g.Data1, g.Data2, g.Data3,
           g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
           g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

int
main(void)
{
    /* The legacy value the already-installed "VCA Node" adapter carries. */
    printf("%-16s {9D3E5F21-6B47-4C8E-A152-370C9E64B815}\n", L"VCA Node (fixed)");
    show(L"VCA Node");
    show(L"VCA Node0");
    show(L"VCA Node1");
    show(L"VCA Node2");
    show(L"VCA Node Test");
    show(L"VCA Node A");
    show(L"VCA Node B");
    return 0;
}
