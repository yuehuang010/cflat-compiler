#include "PageBlock.h"
#include <new>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

PageBlock::PageBlock()
    : bytes_(static_cast<std::byte*>(VirtualAlloc(nullptr, kSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
{
    if (bytes_ == nullptr) throw std::bad_alloc();
}

PageBlock::~PageBlock()
{
    if (bytes_ != nullptr) VirtualFree(bytes_, 0, MEM_RELEASE);
}

void PageBlock::Discard() { VirtualFree(bytes_, kSize, MEM_DECOMMIT); }

#else
#include <sys/mman.h>

PageBlock::PageBlock()
{
    void* pages = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (pages == MAP_FAILED) throw std::bad_alloc();
    bytes_ = static_cast<std::byte*>(pages);
}

PageBlock::~PageBlock()
{
    if (bytes_ != nullptr) munmap(bytes_, kSize);
}

void PageBlock::Discard()
{
    mmap(bytes_, kSize, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
}
#endif
