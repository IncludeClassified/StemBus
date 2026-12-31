// Include once per executable after its own allocateProbed. Every delete must free the probe header base.
STEMWISE_ALLOCATION_HOOK void *operator new(std::size_t size) {
    return allocateProbed(size, alignof(std::max_align_t));
}

STEMWISE_ALLOCATION_HOOK void *operator new[](std::size_t size) {
    return ::operator new(size);
}

STEMWISE_ALLOCATION_HOOK void operator delete(void *allocation) noexcept {
    if (allocation) std::free(stemwise::test::allocationForProbe(allocation).base);
}

STEMWISE_ALLOCATION_HOOK void operator delete[](void *allocation) noexcept {
    if (allocation) std::free(stemwise::test::allocationForProbe(allocation).base);
}

STEMWISE_ALLOCATION_HOOK void operator delete(void *allocation, std::size_t) noexcept {
    if (allocation) std::free(stemwise::test::allocationForProbe(allocation).base);
}

STEMWISE_ALLOCATION_HOOK void operator delete[](void *allocation, std::size_t) noexcept {
    if (allocation) std::free(stemwise::test::allocationForProbe(allocation).base);
}

STEMWISE_ALIGNED_ALLOCATION_HOOKS(allocateProbed, ::operator delete)
