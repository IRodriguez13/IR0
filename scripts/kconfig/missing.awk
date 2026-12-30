# SPDX-License-Identifier: GPL-3.0-only
# awk -f missing.awk setup/Kconfig .config: the options that the second does
# not know, one a line.
NR == FNR { if ($1 == "config") want[$2] = 1; next }
{
	sub(/^# /, "")
	sub(/^CONFIG_/, "")
	sub(/[= ].*/, "")
	delete want[$0]
}
END { for (name in want) print name }
