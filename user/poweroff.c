/* poweroff.c — выключить питание (ACPI S5). Вся работа — в power_cmd.h. */
#include "power_cmd.h"

int main(int argc, char **argv)
{
    return power_main(argc, argv, "poweroff", POWEROFF);
}
