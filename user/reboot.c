/* reboot.c — перезагрузить машину. Вся работа — в power_cmd.h. */
#include "power_cmd.h"

int main(int argc, char **argv)
{
    return power_main(argc, argv, "reboot", RESTART);
}
