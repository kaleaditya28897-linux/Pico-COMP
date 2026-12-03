/* Added to the UI link: static data must end at least 8 KB below the stack, which leaves room for
 * newlib's heap (only sscanf and the float conversions allocate, a few KB at most). The stack is
 * PICO_STACK_SIZE below __StackTop and reaches down into main RAM. */
ASSERT(__bss_end__ + 0x2000 <= __StackBottom,
       "UI RAM: static data ends within 8 KB of the stack; shrink a static buffer")
