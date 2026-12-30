// SPDX-License-Identifier: MIT
/* What the charger driver does against heat, against the model of mt6893_charge_test.cpp, which includes this. */
#pragma once

/* With malum_charge=1 the next supply does not get the old one's limit, but what it offers, 1.5 A and what there was at most. */
static void unplugged_while_hot() {
    for (const auto &[offer, before] : {std::pair{3000, 2500}, std::pair{1500, 2500}, std::pair{500, 2500},
                                        std::pair{0, 2500}, std::pair{3000, 1000}})
        for (const bool boost : {false, true}) { /* the port gives power in between */
            reset("malum_charge=1", true);
            g_chip[0x13] = chg::with_input(g_chip[0x13], before);
            started();
            go(200u, [=](uint32_t look) {
                g_reading.board_mc =
                    (look >= 20u && look < 60u) || (look >= 120u && look < 140u) ? 58000 : 40000;
                if (look == 40u) g_plugged = false, g_boost = boost, g_contract = 0;
                if (look == 50u) g_plugged = true, g_boost = false, g_offer = g_really = offer;
                if (look > 22u && look < 60u) CHECK(limit() == 500);
                if (look > 122u && look < 140u) CHECK(limit() == 500 && current() == 500);
            });
            run();
            const int32_t most = before < 1500 ? before : 1500;
            CHECK(limit() == (offer < 500 ? 500 : offer < most ? offer : most) && current() == 1500);
        }
    /* While the charger is silent nobody sees whether it is another one. */
    reset("malum_charge=1", true);
    started();
    go(200u, [](uint32_t look) {
        g_reading.board_mc = look >= 20u && look < 80u ? 58000 : 40000;
        g_dead = look >= 40u && look < 60u;
        if (look == 45u) g_contract = 0, g_offer = g_really = 500;
    });
    run();
    CHECK(limit() == 500 && current() == 1500);
    /* A moment of silence is the same supply. */
    reset("malum_charge=1", true);
    started();
    go(200u, [](uint32_t look) {
        g_reading.board_mc = look >= 20u && look < 80u ? 58000 : 40000;
        g_dead = look >= 40u && look < 43u;
    });
    run();
    CHECK(limit() == 1500 && current() == 1500);
    /* In the minute after refused writes. */
    reset("malum_charge=1", true);
    started();
    go(300u, [](uint32_t look) {
        g_reading.board_mc = look >= 20u && look < 60u ? 58000 : look < 100u ? 44000 : 40000;
        g_deaf = look >= 60u && look < 70u; /* the way back is refused */
        if (look == 80u) g_plugged = false, g_contract = 0;
        if (look == 90u) g_plugged = true, g_offer = g_really = 500;
    });
    run();
    CHECK(limit() == 500 && current() == 1500 && logged("only reading from now on"));
}

/* 9 V: against heat the battery's limit goes down and comes back, in every mode. The model catches a write to the input. */
static void nine_volts() {
    for (const char *args : {"malum_charge=1", "malum_charge=2", "malum_charge=3"})
        for (const bool blind : {false, true}) {
            reset(args, true);
            g_chip[0x16] = 0x4Eu;
            started();
            go(200u, [=](uint32_t look) {
                const bool hot = look >= 20u && look < 60u;
                g_reading.board_mc = hot && !blind ? 58000 : 40000;
                g_fresh = !hot || !blind;
                if (look < 20u) CHECK(g_writes == 0u);
                if (look > 27u && look < 60u) CHECK(current() == 500);
                CHECK(limit() == 1500);
            });
            run();
            CHECK(current() == 1500 && g_writes == 2u);
            const bool more = std::strcmp(args, "malum_charge=1") != 0;
            CHECK(chg::quiesce(200u) && limit() == 1500 && current() == (more ? 500 : 1500));
        }
    /* What is not known otherwise either is left alone. */
    reset("malum_charge=1", true);
    g_chip[0x16] = 0x4Eu;
    g_chip[0x12] = 0x13u;
    g_reading.board_mc = 58000;
    started();
    go(60u);
    run();
    CHECK(g_writes == 0u && logged("does not know"));
}

static void heat_flaps() {
    /* The charger's own bit, which goes away with the load: one change a minute, not one a second. */
    reset("malum_charge=1", true);
    started();
    uint32_t changes = 0u;
    int32_t last = limit();
    go(240u, [&](uint32_t look) {
        changes += limit() != last;
        last = limit();
        g_chip_hot = look >= 20u && limit() > 500;
    });
    run();
    CHECK(changes >= 3u && changes <= 8u);
    /* One good reading every 7 s does not end "lost". Five in a row do. */
    reset("malum_charge=1", true);
    started();
    go(200u, [](uint32_t look) {
        g_fresh = look < 20u || look >= 140u || look % 7u == 0u;
        if (look > 28u && look < 140u) CHECK(limit() == 500 && current() == 500);
    });
    run();
    CHECK(limit() == 1500 && current() == 1500 && g_writes == 4u);
    /* The chip: 92 C is not cool yet, and the five readings below 90 C have to come one after the other. */
    reset("malum_charge=1", true);
    started();
    go(200u, [](uint32_t look) {
        g_reading.soc_mc = look < 20u    ? 60000
                           : look < 40u  ? 96000
                           : look < 80u  ? 92000
                           : look < 120u ? (look % 4u == 0u ? 91000 : 88000)
                                         : 89000;
        if (look > 27u && look < 120u) CHECK(limit() == 500 && current() == 500);
        if (look > 127u) CHECK(limit() == 1500 && current() == 1500);
    });
    run();
    /* More than this driver ever writes: down against heat, and back to its own most. */
    reset("malum_charge=1", true);
    g_contract = 3000;
    g_chip[0x13] = 0xEAu; /* 3 A */
    g_chip[0x17] = 0x4Cu; /* 2 A */
    started();
    go(100u, [](uint32_t look) { g_reading.board_mc = look >= 20u && look < 40u ? 58000 : 40000; });
    run();
    CHECK(limit() == 1500 && current() == 1500);
}

/* The input's limit cannot be written, the battery's can. */
static void one_refused() {
    reset("malum_charge=1", true);
    g_deaf_input = true;
    started();
    go(100u, [](uint32_t look) {
        if (look >= 20u) g_fresh = false;
        if (look > 28u) CHECK(limit() == 1500 && current() == 500);
    });
    run();
    CHECK(g_writes == 5u && logged("only reading from now on")); /* that is not hidden by the battery's */
    /* Mode 3 has raised the battery's limit, and then nothing is kept any more: the stop still lowers it. */
    reset("malum_charge=3");
    started();
    go(100u, [](uint32_t look) {
        g_deaf = look >= 60u && look < 70u;
        if (look >= 60u) g_reading.board_mc = 46000;
        if (look >= 70u) g_reading.board_mc = 40000;
    });
    run();
    CHECK(current() == 1500 && logged("only reading from now on"));
    g_deaf_input = true;
    CHECK(!chg::quiesce(200u) && current() == 500);
}
