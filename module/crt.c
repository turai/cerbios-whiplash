typedef unsigned int size_t;

void *memcpy(void *destination, const void *source, size_t length)
{
    void *result = destination;
    __asm__ volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(length)::"memory");
    return result;
}

void *memset(void *destination, int value, size_t length)
{
    void *result = destination;
    __asm__ volatile("rep stosb" : "+D"(destination), "+c"(length) : "a"(value) : "memory");
    return result;
}
