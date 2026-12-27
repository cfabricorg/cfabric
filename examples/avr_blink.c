/* ATmega328P / Arduino Uno. PB5 drives the onboard LED. */
int main(void) {
    volatile unsigned char *ddrb = (volatile unsigned char *)0x24;
    volatile unsigned char *portb = (volatile unsigned char *)0x25;
    unsigned char led = 1u << 5;
    *ddrb = *ddrb | led;
    for (;;) {
        *portb = *portb ^ led;
        /* Busy wait for visibility. Timing depends on compiler options. */
        for (volatile unsigned i = 0; i < 60000u; ++i) {}
    }
}
