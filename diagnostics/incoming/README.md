# Диагностика Black_box

Запустите блок PowerShell ниже на своём Windows-компьютере из корня проекта. Он скачает `logs/logs.txt` и текущий debug-лог с ротациями в эту папку, а также запишет сведения о системе одноплатника в `system.txt`.

```powershell
$remote = 'rozmusel@192.168.1.89'
$root = '/home/rozmusel/Desktop/Black_box'
$dest = 'C:\Dev\VS_Code\Black_box\diagnostics\incoming'

New-Item -ItemType Directory -Force (Join-Path $dest 'logs') | Out-Null
scp -r "${remote}:$root/logs/debug" (Join-Path $dest 'logs')
scp "${remote}:$root/logs/logs.txt" (Join-Path $dest 'logs')

$system = "date -Is; uname -a; uptime; free -h; df -h '$root'; printf '\n--- matching services ---\n'; systemctl --no-pager --type=service --all | grep -Ei 'black|telegram|bot.?api' || true"
ssh $remote $system | Set-Content -Encoding utf8 (Join-Path $dest 'system.txt')
```

Если SSH запросит подтверждение ключа хоста, проверьте адрес и подтвердите подключение. Затем введите пароль SSH в терминале; пароль не нужно отправлять в чат.

Добавляйте сюда только файлы, относящиеся к конкретному сбою. Для ошибки объединения пригодятся точное время и 2-3 исходных PDF, на которых она воспроизводится. Перед передачей проверьте PDF на личные или закрытые данные и по возможности используйте копии с нейтральными именами.

Не кладите сюда `.env`, токены, `database/bot.db`, пользовательские логи из `logs/users` или файлы `TGBotAPI/*.binlog`: они могут содержать секреты, сообщения и данные пользователей. Содержимое этой папки игнорируется Git.