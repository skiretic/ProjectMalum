// SPDX-License-Identifier: MIT
/* The same driver as it is built with --ufs-link-start: it starts the link, but cannot write. */
#define TEST_READ_ONLY
#define TEST_LINK_START
#include "mt6893_ufs_driver.cpp"
