/* Негативный гостевой тест: runtime-ошибка деления на ноль (код 3). */
#include <stdio.h>
int main(void) {
    int a = 10, b = 0;
    printf("cc-g2: before=%d\n", a);
    printf("cc-g2: boom=%d\n", a / b);
    return 0;
}
