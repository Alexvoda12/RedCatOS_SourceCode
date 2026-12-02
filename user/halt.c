/* halt.c — остановить ОС, оставив машину включённой. Работа — в power_cmd.h. */
#include "power_cmd.h"

int main(int argc, char **argv)
{
    return power_main(argc, argv, "halt", HALT);
}
