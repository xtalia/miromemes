# miromemes — Xperia Miro (ST23i / mesona)

Дополнения для [postmarketOS/XFCE на Sony Xperia Miro](https://github.com/perryBallo0n/pmos-sony-mesona): TWRP в `boot.img`, меню питания XFCE и безопасные команды перезагрузки. Это не полный Android ROM и не установщик корневой файловой системы.

- **Power:** короткое нажатие гасит или будит экран. Удержание около секунды открывает меню питания на разблокированном телефоне.
- **TWRP:** удерживайте **Vol−** с момента включения либо выберите **Recovery** в меню питания. Программный запрос рассчитан на один запуск; следующий перезапуск обычный.
- **TWRP → Install** открывает встроенное FAT32-хранилище только для чтения. В меню очистки его нет. Перед установкой другого ROM сделайте бэкап `boot`, системного раздела и файлов. Пакет Android, записывающий собственный `boot.img`, заменит этот TWRP.
- **Fastboot:** программный вход зависит от загрузчика Sony. Чтобы войти вручную, выключите телефон, зажмите **Vol+** и подключите USB.

## Собрать boot.img локально

Понадобятся Python 3, C-компилятор для компьютера и кросс-компилятор ARMv7/musl. Входные архивы: [`xperia-miro-pmos-xfce-v4-recovery.zip`](https://github.com/perryBallo0n/pmos-sony-mesona/releases/tag/v4) и `TWRP_miro.zip` для ST23i. TWRP-установщик для Android не запускается: используется только `recovery.tar`.

```sh
cc -std=c11 -O2 src/miro-mkbootelf.c -o miro-mkbootelf
arm-linux-musleabihf-gcc -O2 -static src/miro-recovery-key.c -o miro-recovery-key
python3 scripts/build_miro_twrp_boot.py \
  --firmware xperia-miro-pmos-xfce-v4-recovery.zip --twrp TWRP_miro.zip \
  --key-detector miro-recovery-key --packer miro-mkbootelf \
  --strip-serial --output out/miro-twrp
```

Сборщик выдаёт `boot-twrp.img` и `boot-original.img` для отката. Исходный образ может содержать серийный номер, не публикуйте его. Перед прошивкой проверьте ручной вход в Fastboot. Прошивайте только `boot`, не `userdata`; для отката используйте собственную проверенную копию исходного `boot.img`.

Релизы здесь пока содержат только исходники изменений и инструкции: соответствующий исходный код для конкретных бинарных сборок ядра и старого TWRP ещё не подтверждён. Архивов ROM, исходных дампов, ключей и пользовательских файлов в репозитории нет.
