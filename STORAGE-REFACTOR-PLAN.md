E3 DONE — независимая статическая приёмка gpt-6.3-astra / openai-codex PASS. 3647 обычных и 3630 санитарных проверок PASS, Firefox и чистая сборка PASS. Supervisor остановлен. Следующий шаг только с отдельным разрешением: HARDWARE-TEST-PLAN.md. Устройство NOT TESTED.

## История проверок

Этап E2: второй FAIL разобран, исправлены первая правка, токены записи, отказ повторного Apply, UI и экспорт. 3475/3458 PASS, Firefox PASS, чистая сборка 1470181 Flash, BIN 1476752. Обновлены STORAGE-*.md. Далее заключение deleg_8d25a8f2.

Этап E1: FAIL независимого ревью. Исправлены неопределённый set, восстановление bootstrap и last_fire, очистка legacy, JSON/экспорт, Activate и очередь до commit. Изменения в store/editor/schedule/webhandler, UI и тестах. Повторно 7+7 PASS, Firefox PASS, чистая сборка PASS. Следующий шаг: выводы openai/gpt-6.2-astra deleg_26fe1019. TASK_STATE.md относится к 73e3271.

Этап D: 14/14 PASS (3411 и 3394 проверок), Firefox PASS. Чистая esp32dev PASS: Flash 1467201, RAM 70972, BIN 1473776. STORAGE-MIGRATION.md, STORAGE-TEST-RESULTS.md и HARDWARE-TEST-PLAN.md. Далее разобрать отдельное ревью и повторить после правок. Логи /root/.hermes/cache/scratch/storage.lMmHc7.

Этап C: schedule/webhandler/index.html и тесты: раздельные Import/Apply, обязательная ревизия, защита last_fire, принудительное чтение шаблонов, Firefox 390/900 и 103 mock PASS. В editor обнаружены сбой мишени meta.tmp и bootstrap Apply; поправлены, нужен полный прогон. Назначен независимый openai/gpt-6.2-astra.

Этап B: course_store, course_editor, schedule и host-модели: NVS readback, crs_seq, обход без массива, удаление резерва. PASS store 509/editor 757/scheduler 543, включая 31/32/33/100, обрывы и 2×1000. Далее API, диагностика, повторное ревью. Физический стенд не проверен.

Этап A: Git чист кроме исходного TASK_STATE.md. Прочитаны отчёты и локальный esp32-platformio. tests/test_course_{scheduler,store}.cpp, tests/host/LittleFS.h: RED scheduler 3 ошибки (резерв, восстановление, стресс). Далее логические ACTIVE/DRAFT, временная сборка и миграция без копирования.

# standalone-max-button / 7564077
DONE A — исходники, ограничения, воспроизведение.
DONE B — публикация, миграция, сборка мусора, fault injection.
DONE C — планировщик, API, диагностика и стресс.
DONE D — семь suites, санитайзеры, браузер, чистая сборка.
DONE E — независимое ревью, исправления и отчёты.
NOT TESTED — устройство. TASK_STATE.md синхронизирован по запросу владельца.
