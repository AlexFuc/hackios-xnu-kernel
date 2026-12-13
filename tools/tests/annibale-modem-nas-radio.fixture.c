static void test_radio_interface(void)
{
    static const uint8_t unknown[] = {1,6,0,1,0,0,0,1,0x7e};
    static const uint8_t mixed[] = {1,8,0,1,0,0,0,3,0x0c,0x08,0xff};
    static const uint8_t lte_and_td[] = {1,7,0,1,0,0,0,2,0x09,0x08};
    static const uint8_t invalid_td[] = {1,6,0,1,0,0,0,1,0x0b};
    static const uint8_t td[] = {1,6,0,1,0,0,0,1,0x09};
    static const uint8_t umts[] = {1,6,0,1,0,0,0,1,0x05};
    static const uint8_t gsm[] = {1,6,0,1,0,0,0,1,0x04};
    static const uint8_t no_radio[] = {1,6,0,2,0,0,0,1,0};
    static const uint8_t absent[] = {2,4,0,0,0,0,0};
    static const uint8_t empty_list[] = {1,5,0,2,0,0,0,0};
    static const uint8_t legacy_lte[] = {1,2,0,0xa5,8, 0x17,2,0,0x9c,0xff};
    static const uint8_t legacy_none[] = {1,2,0,0xa5,0};
    static const uint8_t legacy_unknown[] = {1,2,0,0xa5,0x7e};
    static const uint8_t modern_lte[] = {0x14,6,0,0xb0,0xf5,0x9c,0xff,0,0};
    static const uint8_t modern_nr_lte[] = {
        0x14,6,0,0xb0,0xf5,0x9c,0xff,0,0, 0x17,4,0,0xa6,0xff,0,0
    };
    static const uint8_t malformed_nr_lte[] = {
        0x14,6,0,0xb0,0xf5,0x9c,0xff,0,0, 0x17,2,0,0xa6,0xff
    };
    static const struct {
        uint16_t message;
        uint8_t flags;
        const uint8_t *payload;
        size_t size;
        const char *expected;
    } cases[] = {
#define RAT(sample, message, flags, text) {message, flags, sample, sizeof(sample), text}
        RAT(unknown,0x24,4,"Unknown"),
        RAT(mixed,0x24,4,"5G"),
        RAT(lte_and_td,0x24,4,"LTE"),
        RAT(invalid_td,0x24,4,"Unknown"),
        RAT(td,0x24,4,"3G"),
        RAT(umts,0x24,4,"3G"),
        RAT(gsm,0x24,4,"GSM"),
        RAT(absent,0x24,4,"GSM"),
        RAT(no_radio,0x24,4,"None"),
        RAT(umts,0x24,4,"3G"),
        RAT(empty_list,0x24,4,"None"),
        RAT(legacy_lte,0x20,2,"None"),
        RAT(absent,0x20,2,"None"),
        RAT(lte_and_td,0x24,4,"LTE"),
        RAT(modern_nr_lte,0x51,4,"LTE"),
        RAT(legacy_unknown,0x20,2,"LTE"),
        RAT(mixed,0x24,4,"5G"),
        RAT(modern_lte,0x4f,2,"5G"),
        RAT(malformed_nr_lte,0x51,4,"5G"),
        RAT(absent,0x51,4,"5G"),
        RAT(unknown,0x24,4,"Unknown"),
        RAT(legacy_none,0x20,2,"Unknown"),
        RAT(modern_nr_lte,0x51,4,"Unknown"),
#undef RAT
    };
    advertise(true, 0, 17);
    unsigned failures = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rx(0, 17, cases[i].flags, 1, cases[i].message, cases[i].payload, (uint16_t)cases[i].size, false);
        if (strcmp(published_rat, cases[i].expected)) {
            fprintf(stderr, "RAT case %u: expected %s, got %s\n", i, cases[i].expected, published_rat);
            failures++;
        }
    }
    assert(failures == 0);
    rx(0, 17, 2, 1, 0x20, legacy_lte, sizeof(legacy_lte), false);
    assert(modem_status.rsrp_dbm == -91 && modem_status.signal_bars == 3);
    rx(0, 17, 4, 1, 0x51, modern_nr_lte, sizeof(modern_nr_lte), false);
    assert(modem_status.rsrp_dbm == -90 && modem_status.signal_bars == 3);
    rx(0, 17, 4, 1, 0x51, malformed_nr_lte, sizeof(malformed_nr_lte), false);
    assert(modem_status.rsrp_dbm == -100 && modem_status.signal_bars == 2);
    rx(0, 17, 4, 1, 0x51, absent, sizeof(absent), false);
    assert(modem_status.rsrp_dbm == -100 && modem_status.signal_bars == 2);
    advertise(false, 0, 17);
    memset(&modem_status, 0, sizeof(modem_status));
}
