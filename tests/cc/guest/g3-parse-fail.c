/* Негативный гостевой тест: ошибка разбора — goto не поддерживается (код 2). */
int main(void) {
    goto here;
here:
    return 0;
}
