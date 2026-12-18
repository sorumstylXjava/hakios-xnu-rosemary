#!/bin/sh
# Native tests of MT6785 touch, WACS2, BATON, MFG clock and CONNSYS AP sequencing.
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d "${TMPDIR:-/tmp/opencode}/mt6785-test.XXXXXXXX")
trap 'rm -f "$out/test_drivers" "$out/test_connsys" "$out/wifi_power_test" "$out/emi_test" "$out/rompatch_test" "$out/wmt_test" "$out/wlan_test"; rmdir "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I drivers/core -I xnu/files/bsd \
     tools/mt6785-test/test_drivers.c \
     mtk/mt6785/drivers/input/hakios.mtk6785_touch_frame.c \
     mtk/mt6785/drivers/input/hakios.mtk6785_touch_hw.c \
    mtk/mt6785/drivers/gpu/hakios.mtk6785_mfg_clock.c \
    mtk/mt6785/drivers/power/hakios.mtk6785_wacs2.c -o "$out/test_drivers"
"$out/test_drivers"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I drivers/core \
     tools/mt6785-test/test_connsys.c mtk/mt6785/drivers/wifi/hakios.mtk6785_connsys_ap.c \
     -o "$out/test_connsys"
"$out/test_connsys"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I drivers/core -I mtk/mt6785/drivers/wifi \
     tools/mt6785-test/wifi_power_test.c mtk/mt6785/drivers/wifi/hakios.mtk6785_connsys_power.c \
     -o "$out/wifi_power_test"
"$out/wifi_power_test"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I drivers/core \
     tools/mt6785-test/emi_test.c -o "$out/emi_test"
"$out/emi_test"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I drivers/core \
     tools/mt6785-test/rompatch_test.c mtk/mt6785/drivers/wifi/hakios.mtk6785_rompatch.c \
     -o "$out/rompatch_test"
"$out/rompatch_test"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I drivers/core \
     tools/mt6785-test/wmt_test.c mtk/mt6785/drivers/wifi/hakios.mtk6785_wmt.c \
     -o "$out/wmt_test"
"$out/wmt_test"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I drivers/core \
     tools/mt6785-test/wlan_test.c mtk/mt6785/drivers/wifi/hakios.mtk6785_wlan.c \
     -o "$out/wlan_test"
"$out/wlan_test"
