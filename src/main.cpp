#include <csignal>  // Стандартные библиотеки
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <filesystem>
#include <chrono>
#include <set>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <queue>

#include <tgbot/tgbot.h>    // Библиотеки подключённые через vcpkg
#include <tgbot/net/CurlHttpClient.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include "spdlog/spdlog.h"
#include "spdlog/sinks/daily_file_sink.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/sinks/basic_file_sink.h"

#include "databasics/database.h"    // Подключение самописных подмодулей
#include "TGkeyboards/TGkeyboards.h"
#include "TGPatches.h"
#include "logging.h"
#include "pdf/pdf.h"
#include "YaDisk/YaDisk.h"

using namespace std;
using namespace TgBot;

namespace fs = std::filesystem;

enum UserStatus
{
    REGISTRATION,
    START,
    LECTURE,
    SEMINAR,
    SETTINGS,
    ADMINISTRATION,
    FEEDBACK,
    ARCHIVE
};
enum UserAccess
{
    DEFAULT,
    PREMIUM,
    ADMIN
};

#define PRICE 30000 // 300.00 RUB

std::atomic<bool> g_stopRequested{false};
std::condition_variable g_shutdownCondition;
std::mutex g_shutdownMutex;

struct WatermarkTask {
    int64_t chatId;
    std::string sourcePath;
    std::string outputPath;
    int64_t scheduledAt;
};

struct MergeTask {
    int64_t chatId;
    std::string username;
    std::string subjectName;
    std::string subjectType;
    std::string subjectTypePluralTitle;
    std::string groupName;
    std::string userFolder;
    std::string outputPath;
    std::vector<std::string> inputFiles;
    int8_t fileType;
    int first;
    int last;
    bool alternativeDownload;
};

std::queue<WatermarkTask> g_watermarkTasks;
std::mutex g_watermarkMutex;
std::condition_variable g_watermarkCondition;

std::queue<MergeTask> g_mergeTasks;
std::mutex g_mergeMutex;
std::condition_variable g_mergeCondition;

void handleShutdownSignal(int) {
    g_stopRequested.store(true, std::memory_order_release);
}

void DeadHand(Bot &bot, int64_t chatId, const string& errorText) {
    try {
        bot.getApi().sendMessage(chatId, "Произошла ошибка:\n" + errorText);
    }
    catch (const exception& notifyError) {
        spdlog::error("Не удалось отправить уведомление об ошибке: {}", notifyError.what());
    }
}

string getRequiredEnv(const char* name) {   // Функция для корректной обработки ошибок при получении переменных окружения
    const char* value = std::getenv(name);

    if (value == nullptr || *value == '\0') {
        throw runtime_error(
            string("Environment variable is not set: ") + name
        );
    }

    return value;
}

void deleteMessageIfExists(Bot &bot, int64_t chatId, int32_t messageId) { // Удаление существующих сообщений
    if (messageId == 0)
        return;

    try {
        bot.getApi().deleteMessage(chatId, messageId);
    }
    catch (const exception &error) {
        spdlog::warn("Не получилось удалить сообщение {} в чате {}: {}", messageId, chatId, error.what());
    }
}

void notifyNewFileSubscribers(Bot &bot, Database &db, std::shared_ptr<spdlog::logger> user_logs, const string& token,
                              const string& subjectName, int8_t type,
                              const string& groupName, const string& filePath) {
    for (const int64_t chatId : getSubjectSubscribers(db, subjectName, groupName, type)) {
        try {
            SendDocumentViaLocalServer("http://127.0.0.1:8081", token, chatId,
                                       filePath, "application/pdf",
                                       "Подписка на " + subjectName + " " + (type ? "Лекция" : "Семинар"), "HTML");
            recordDownloadedFileByPath(db, chatId, filePath);
            user_logs->info("{}| Подписка {} {}", getUsername(db, chatId), subjectName, type);

        }
        catch (const exception& error) {
            spdlog::warn("Не получилось уведомить {} о файле '{}': {}", chatId, filePath, error.what());
            user_logs->error("{}| Ошибка подписки {} {}", getUsername(db, chatId), subjectName, type);
        }
    }
}

void notifyUpdatedFileRecipients(Bot &bot, Database &db, std::shared_ptr<spdlog::logger> user_logs, const string& token,
                                 const string& subjectName, int8_t type,
                                 const string& groupName, int8_t count,
                                 const string& filePath) {
    for (const int64_t chatId : getFileNotificationRecipients(db, subjectName, groupName, type, count)) {
        try {
            SendDocumentViaLocalServer("http://127.0.0.1:8081", token, chatId,
                                       filePath, "application/pdf",
                                       "Уведомление об изменении " + subjectName + " " + (type ? "Лекция" : "Семинар"), "HTML");
            user_logs->info("{}| Уведомление {} {}", getUsername(db, chatId), subjectName, type);
        }
        catch (const exception& error) {
            spdlog::warn("Не получилось уведомить {} о изменённом файле '{}': {}", chatId, filePath, error.what());
            user_logs->error("{}| Ошибка уведомления {} {}", getUsername(db, chatId), subjectName, type);
        }
    }
}


void handleConsoleCommand(Bot &bot, const std::string &token,
                          const std::string &line, SQLite::Database &db)
{
    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;

    if (cmd == "help") {
        std::cout << "Available commands:\n";
        std::cout << "  send \"user_id\" \"message\"\n";
        std::cout << "  sendfile \"user_id\" \"absolute_path\"\n";
        std::cout << "  access \"user_id\" \"default|premium|admin\"\n";
        std::cout << "  delete \"user_id\"\n";
        return;
    }

    if (cmd == "access") {
        std::string userIdStr;
        std::string accessLevel;
        iss >> userIdStr >> accessLevel;
        if (userIdStr.empty() || accessLevel.empty()) {
            std::cout << "Usage: access \"user_id\" \"default|premium|admin\"\n";
            return;
        }

        if (userIdStr.size() >= 2 && userIdStr.front() == '"' && userIdStr.back() == '"')
            userIdStr = userIdStr.substr(1, userIdStr.size() - 2);
        if (accessLevel.size() >= 2 && accessLevel.front() == '"' && accessLevel.back() == '"')
            accessLevel = accessLevel.substr(1, accessLevel.size() - 2);

        int access;
        if (accessLevel == "default") {
            access = DEFAULT;
        } else if (accessLevel == "premium") {
            access = PREMIUM;
        } else if (accessLevel == "admin") {
            access = ADMIN;
        } else {
            std::cout << "Access level must be default, premium or admin\n";
            return;
        }

        const long long userId = std::stoll(userIdStr);
        setUserAccess(db, userId, access);
        spdlog::info("Админ изменил уровень доступа пользователя {} {} на {}", getUsername(db, userId), userId, accessLevel);
        std::cout << "Access level for user " << userId << " set to " << accessLevel << "\n";
        return;
    }

    if (cmd == "send") {
        std::string userIdStr;
        iss >> userIdStr;
        if (userIdStr.empty()) {
            std::cout << "Usage: send \"user_id\" \"message\"\n";
            return;
        }

        std::string message;
        std::getline(iss, message);
        if (!message.empty() && message[0] == ' ')
            message.erase(0, 1);

        if (message.size() >= 2 && message.front() == '"' && message.back() == '"')
            message = message.substr(1, message.size() - 2);

        const long long userId = std::stoll(userIdStr);
        auto msg = bot.getApi().sendMessage(userId, message);
        spdlog::info("Админ пользователю {} {}: {}", getUsername(db, userId), userId, msg->text);
        std::cout << "Message sent to user " << userId << "\n";
        return;
    }

    if (cmd == "sendfile") {
        std::string userIdStr;
        iss >> userIdStr;

        std::string filePath;
        std::getline(iss, filePath);
        if (!filePath.empty() && filePath[0] == ' ')
            filePath.erase(0, 1);

        if (userIdStr.empty() || filePath.empty()) {
            std::cout << "Usage: sendfile \"user_id\" \"absolute_path\"\n";
            return;
        }

        if (filePath.size() >= 2 && filePath.front() == '"' && filePath.back() == '"')
            filePath = filePath.substr(1, filePath.size() - 2);

        const fs::path path = fs::u8path(filePath);
        if (!path.is_absolute() || !fs::is_regular_file(path)) {
            std::cout << "File path must point to an existing regular file with an absolute path\n";
            return;
        }

        const long long userId = std::stoll(userIdStr);
        const std::string fileId = SendDocumentViaLocalServer(
            "http://127.0.0.1:8081", token, userId, filePath, "");
        if (fileId.empty()) {
            std::cout << "Failed to send file to user " << userId << "\n";
            return;
        }

        spdlog::info("Админ отправил файл '{}' пользователю {} {}", filePath, getUsername(db, userId), userId);
        std::cout << "File sent to user " << userId << "\n";
        return;
    }

    if(cmd == "delete") {
        std::string userIdStr;
        iss >> userIdStr;
        if (userIdStr.empty()) {
            std::cout << "Usage: delete \"user_id\"\n";
            return;
        }

        const long long userId = std::stoll(userIdStr);
        deleteUser(db, userId);
        spdlog::info("Админ удалил пользователя {} {}", getUsername(db, userId), userId);
        std::cout << "User " << userId << " deleted\n";
        return;
    }

    if (!cmd.empty()) {
        std::cout << "Unknown command. Type help\n";
    }
}

int main() {
    auto user_logs = spdlog::daily_logger_mt("user_logs", "logs/users/users.txt", 0, 0); // Файл для записи сообщений от пользователей с ежедневной ротацией в 00:00
    user_logs->set_pattern("[%Y-%m-%d %H:%M:%S] %v");                                    // Шаблон для записей в этом файле

    multisink_logger("console", "logs/console.txt"); // Файл логов по умолчанию дублируется в терминал

    auto feedback = spdlog::basic_logger_mt("feedback", "logs/feedback.txt");
    feedback->set_pattern("[%Y-%m-%d %H:%M:%S] %v");

    Database bd("database/bot.db", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    bd.setBusyTimeout(5000);
    initDB(bd);

    string token;
    string YaToken;
    string providerToken;
    int64_t deadHandChatId;   // Чат для уведомлений об ошибках

    try {
        token = getRequiredEnv("TELEGRAM_BOT_TOKEN");
        YaToken = getRequiredEnv("YADISK_TOKEN");
        providerToken = getRequiredEnv("TELEGRAM_PAYMENT_PROVIDER_TOKEN");
        deadHandChatId = stoll(getRequiredEnv("DEAD_HAND_CHAT_ID"));
    }
    catch (const exception& error) {
        cerr << "Configuration error: " << error.what() << endl;
        spdlog::critical("Ошибка переменной среды: {}", error.what());
        spdlog::default_logger()->flush();
        return EXIT_FAILURE;
    }

    CurlHttpClient curlHttpClient;

    Bot bot(token, curlHttpClient, "http://127.0.0.1:8081");
    #ifdef _WIN32
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
    #endif
    thread consoleThread([&bot, &bd, &token, deadHandChatId]() {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line.empty())
                continue;
            try {
                handleConsoleCommand(bot, token, line, bd);
            }
            catch (const std::exception& error) {
                const string errorText = "Ошибка консольной команды:\n" + string(error.what());
                std::cerr << errorText << "\n";
                spdlog::error(errorText);
                DeadHand(bot, deadHandChatId, errorText);
            }
        } });
    consoleThread.detach();

    thread watermarkWorker([&bot, deadHandChatId]() {
        Database workerDb(
            "database/bot.db",
            SQLite::OPEN_READWRITE
        );

        while (!g_stopRequested.load(std::memory_order_acquire)) {
            WatermarkTask task;
            {
                std::unique_lock<std::mutex> lock(g_watermarkMutex);
                g_watermarkCondition.wait(lock, [] {
                    return g_stopRequested.load(std::memory_order_acquire) || !g_watermarkTasks.empty();
                });

                if (g_stopRequested.load(std::memory_order_acquire) && g_watermarkTasks.empty())
                    break;

                task = std::move(g_watermarkTasks.front());
                g_watermarkTasks.pop();
            }

            try {
                if (pdfAddWatermark(task.sourcePath, task.outputPath) != 0) {
                    throw runtime_error("Не удалось наложить watermark на файл " + task.sourcePath);
                }
                setDelayedFile(workerDb, task.chatId, task.outputPath, task.scheduledAt);
            }
            catch (const exception& error) {
                const string errorText = "Ошибка фонового наложения watermark для пользователя " +
                    to_string(task.chatId) + ":\n" + error.what();
                spdlog::error(errorText);
                DeadHand(bot, deadHandChatId, errorText);
            }
        }

        spdlog::info("Поток наложения watermark завершён");
    });

    thread delayedFiles([&bot, &token, &user_logs, deadHandChatId]() {
        Database workerDb(
            "database/bot.db",
            SQLite::OPEN_READWRITE
        );
        workerDb.setBusyTimeout(5000);

        while (!g_stopRequested.load(std::memory_order_acquire)) {
            try {
                const vector<pair<int64_t, string>> files = getDelayedFiles(workerDb);

                for (const auto& file : files) {
                    try {
                        spdlog::info("Попытка отправить отложенный файл пользователю {}: {}", file.first, file.second);
                        const string sentFileId = SendDocumentViaLocalServer(
                            "http://127.0.0.1:8081",
                            token,
                            file.first,
                            file.second,
                            "application/pdf",
                            "",
                            "HTML"
                        );
<<<<<<< HEAD

                        if (sentFileId.empty()) {
                            spdlog::error("Не удалось отправить отложенный файл пользователю {}; задача останется в очереди: {}", file.first, file.second);
                            continue;
                        }

                        const string sourcePath = file.second.starts_with("temp/")
                            ? file.second.substr(5)
                            : file.second;
                        recordDownloadedFileByPath(workerDb, file.first, sourcePath);
                        deleteDelayedFile(workerDb, file.first, file.second);
                        fs::remove(fs::u8path(file.second));
                        spdlog::info("Отложенный файл отправлен пользователю {} {}: {}", getUsername(workerDb, file.first), file.first, file.second);
                        user_logs->info("{}| Отправка отложенного файла {}", file.first, file.second.substr(file.second.find_last_of("/\\") + 1));
=======

                        if (!sentFileId.empty()) {
                            const string sourcePath = file.second.starts_with("temp/")
                                ? file.second.substr(5)
                                : file.second;
                            deleteDelayedFile(workerDb, file.first, file.second);
                            recordDownloadedFileByPath(workerDb, file.first, sourcePath);
                            fs::remove(fs::u8path(file.second));
                            spdlog::info("Отправка отложенного файла пользователю {} {}: {}", getUsername(workerDb, file.first), file.first, file.second);
                            user_logs->info("{}| Отправка отложенного файла {}", getUsername(workerDb, file.first), file.second.substr(file.second.find_last_of("/\\") + 1));
                        }
                    }
                    catch (const exception& error) {
                        spdlog::error("Ошибка обработки отложенного файла '{}' для пользователя {}: {}", file.second, file.first, error.what());
>>>>>>> b4a3b0b8e5c51b9b6c00e1543e916c9a3e0f3c95
                    }
                    catch (const exception& error) {
                        spdlog::error("Ошибка отправки отложенного файла пользователю {}; задача останется в очереди: {}: {}", file.first, file.second, error.what());
                    }
                }
            }
            catch (const exception& error) {
                const string errorText = "Ошибка в потоке отложенных файлов:\n" + string(error.what());
                spdlog::error(errorText);
                DeadHand(bot, deadHandChatId, errorText);
            }

            std::unique_lock<std::mutex> lock(g_shutdownMutex);
            g_shutdownCondition.wait_for(lock, chrono::seconds(60), [] {
                return g_stopRequested.load(std::memory_order_acquire);
            });
        }

        spdlog::info("Поток отложенных файлов завершён");
    });

    thread mergeWorker([&bot, &user_logs, token, YaToken]() mutable {
        Database workerDb(
            "database/bot.db",
            SQLite::OPEN_READWRITE
        );

        while (true) {
            MergeTask task;
            {
                std::unique_lock<std::mutex> lock(g_mergeMutex);
                g_mergeCondition.wait(lock, [] {
                    return g_stopRequested.load(std::memory_order_acquire) || !g_mergeTasks.empty();
                });

                if (g_stopRequested.load(std::memory_order_acquire) && g_mergeTasks.empty())
                    break;

                task = std::move(g_mergeTasks.front());
                g_mergeTasks.pop();
            }

            try {
                spdlog::info("Начато объединение {} файлов для пользователя {}", task.inputFiles.size(), task.chatId);
                if (pdfMerge(task.inputFiles, task.outputPath) != 0)
                    throw runtime_error("Не удалось объединить PDF-файлы");

                if (task.alternativeDownload) {
                    const string range = task.first == 1 && task.last == static_cast<int>(task.inputFiles.size())
                        ? "1-" + to_string(task.last)
                        : to_string(task.first) + "-" + to_string(task.last);
                    const string remotePath = "app:/" + task.userFolder + "/" + task.groupName + " " +
                        task.subjectName + " " + task.subjectType + " " + range + ".pdf";
                    const string publicLink = uploadFileToYandexDisk(YaToken, task.outputPath, remotePath);
                    if (publicLink.empty())
                        throw runtime_error("Не удалось загрузить объединенный файл на Яндекс.Диск");
                    bot.getApi().sendMessage(task.chatId, "Файл доступен по ссылке: " + publicLink);
                } else {
                    const string sentFileId = SendDocumentViaLocalServer(
                        "http://127.0.0.1:8081",
                        token,
                        task.chatId,
                        task.outputPath,
                        "application/pdf",
                        "",
                        "HTML"
                    );
                    if (sentFileId.empty())
                        throw runtime_error("Локальный Telegram API не подтвердил отправку файла");
                }

                for (int count = task.first; count <= task.last; ++count)
                    recordDownloadedFile(workerDb, task.chatId, task.subjectName, task.groupName, task.fileType, static_cast<int8_t>(count));

                user_logs->info("{}| Скачал объединенный файл {} {} {}-{}", task.username, task.subjectName, task.subjectType, task.first, task.last);
                bot.getApi().sendMessage(task.chatId, "Файл подготовлен и отправлен");
                fs::remove(fs::u8path(task.outputPath));
                spdlog::info("Объединенный файл отправлен пользователю {}", task.chatId);
            }
            catch (const exception& error) {
                spdlog::error("Ошибка объединения/отправки файла пользователю {}: {}", task.chatId, error.what());
                try {
                    bot.getApi().sendMessage(task.chatId, "Не удалось подготовить или отправить файл. Попробуйте позже.");
                }
                catch (const exception& notifyError) {
                    spdlog::error("Не удалось уведомить пользователя {} об ошибке объединения: {}", task.chatId, notifyError.what());
                }
            }
        }

        spdlog::info("Поток объединения файлов завершён");
    });

    bot.getEvents().onAnyMessage([&bot, &user_logs, &feedback, &bd, &token, deadHandChatId](Message::Ptr message) {
        try {
            user_logs->info("{}: {}", message->from->username.c_str(), message->text.c_str());
            spdlog::info("{} {}: {}", message->from->username, message->from->id, message->text.c_str());
            string Id = checkId(bd, message->from->id);
                if (Id.empty()) {
                    user_logs->info("{}| Новый пользователь", message->from->username);
                    string username = message->from->username.empty() ? message->from->firstName + " " + message->from->lastName : "@" + message->from->username;
                    addUser(bd, message->from->id, username);
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard({"Далее"});
                bot.getApi().sendPhoto(message->chat->id, getMediaIdFromDatabase(bd , "logo"),
                "Добро пожаловать в обновлённую версию бота!\nБот стал быстрее и удобнее, а также получил новые функции.",
                nullptr, keyboard, "Markdown"
                );
                return;
                }
            if (UserState(bd, message->chat->id) == FEEDBACK) {
                if (message->text == "/start"){
                    setUserState(bd, message->chat->id, START);
                    return;
                }
                if (message->text.empty() == false) {
                    user_logs->info("{}| Оставил отзыв", message->from->username.c_str());
                    feedback->info("{}: {}", message->from->username.c_str(), message->text.c_str());
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard({"Назад"});
                    auto reaction = make_shared<ReactionTypeEmoji>();
                    reaction->emoji = "👍";
                    bot.getApi().setMessageReaction(message->chat->id, message->messageId, {reaction});
                    bot.getApi().sendMessage(message->chat->id, "Спасибо за ваш отзыв!");
                    return;
                }
            }
            if (message->document != nullptr) {
                const auto file = bot.getApi().getFile(message->document->fileId);
                user_logs->info("{}| Отправил файл {}", message->from->username.c_str(), message->document->fileName);
                spdlog::info("{} {}| Файл сохранён в {}", message->from->username, message->from->id, file->filePath);

                if (UserAccess(bd, message->from->id) == ADMIN && message->document->mimeType == "application/pdf") {
                    subject sub(bd, message->document->fileName, getGroupName(bd, message->chat->id));
                    bool upd = !message->caption.empty() && message->caption.find_first_not_of("0123456789") == std::string::npos;
                    if (upd == true) {
                        spdlog::info("Изменение файла: {} номер {}", message->document->fileName, message->caption);
                        user_logs->info("{}| Изменение файла: {} номер {}", message->from->username.c_str(), message->document->fileName, message->caption);
                        sub.count = stoi(message->caption);
                    }
                    string newFilePath = "files/" + getGroupName(bd, message->chat->id) + "/" + sub.name + " " + (sub.type == 0 ? "Лекция" : "Семинар") + " " + to_string(sub.count) + ".pdf";
                    const string groupName = getGroupName(bd, message->chat->id);
                    if (sub.count == 1) addGroupSubject(bd, sub.name, sub.type, getGroupName(bd, message->chat->id));
                    if (!fs::exists(fs::u8path("files/" + getGroupName(bd, message->chat->id)))) {
                        fs::create_directories(fs::u8path("files/" + getGroupName(bd, message->chat->id)));
                    }
                    if (fs::exists(fs::u8path(newFilePath))) {
                        fs::remove(fs::u8path(newFilePath));
                    }
                    fs::rename(fs::u8path(file->filePath), fs::u8path(newFilePath));
                    string fileId = SendDocumentViaLocalServer("http://127.0.0.1:8081", token,
                                                                  message->chat->id,
                                                                  newFilePath,
                                                                  "application/pdf",
                                                                  "", "HTML");
                    if (fileId.empty()) {
                        bot.getApi().sendMessage(message->chat->id, "Не удалось вернуть файл через локальный сервер");
                    }
                    if (upd == false) {
                        sub.insert(bd, newFilePath, fileId, groupName);
                        if (!fileId.empty()) {
                            notifyNewFileSubscribers(bot, bd, user_logs, token, sub.name, sub.type, groupName, newFilePath);
                        }
                        bot.getApi().sendMessage(message->chat->id, "Файл успешно добавлен в базу данных");
                    } else {
                        sub.update(bd, fileId, newFilePath, groupName);
                        if (!fileId.empty()) {
                            notifyUpdatedFileRecipients(bot, bd, user_logs, token, sub.name, sub.type, groupName, sub.count, newFilePath);
                        }
                        bot.getApi().sendMessage(message->chat->id, "Файл успешно обновлён в базе данных");
                    }
                } else {
                    bot.getApi().sendMessage(message->chat->id, "Эмм... ладно, спасибо, я посмотрю на досуге");
                }
            }
            if (message->photo.empty() == false) {
                string fileId;
                while (fileId.empty()) {
                    fileId = bot.getApi().getFile(message->photo.back()->fileId)->filePath;
                    user_logs->info("{}| Отправил фото: {}", message->from->username.c_str(), fileId);
                    spdlog::info("{} {}| Отправил фото: {}", message->from->username, message->from->id, fileId);
                }
                bot.getApi().sendMessage(message->chat->id, "Эмм... ладно, спасибо, я посмотрю на досуге");
            }
            
            
        }
        catch (const exception &error) {
            const string errorText = "Ошибка обработки сообщения от " +
                message->from->username + "-" + to_string(message->from->id) +
                ":\n" + error.what();
            spdlog::error(errorText);
            DeadHand(bot, deadHandChatId, errorText);
            bot.getApi().sendMessage(message->chat->id, "Возникла ошибка, попробуйте позже");
        } });

    bot.getEvents().onCallbackQuery([&bot, &user_logs, &bd, &token, &YaToken, &providerToken, deadHandChatId](CallbackQuery::Ptr query) {
        bool callbackAnswered = false;
        auto answerCallback = [&](const string& text = string()) {
            if (!callbackAnswered) {
                bot.getApi().answerCallbackQuery(query->id, text);
                callbackAnswered = true;
            }
        };
        try {
        spdlog::info("{} {}: {}", query->from->username, query->from->id, query->data.c_str());
        if (checkId(bd, query->from->id) == "") {
            bot.getApi().sendMessage(query->from->id, "Предыдущие команды не работают, введите /start");
            return;
        }
        if (query->message->messageId != getLastMenuMessageId(bd, query->from->id) && UserState(bd, query->from->id) > REGISTRATION) {
            answerCallback("Это меню устарело, используйте актуальное");
            deleteMessageIfExists(bot, query->message->chat->id, query->message->messageId);
            user_logs->info("{}| Удалено старое меню", query->from->username.c_str(), query->message->messageId);
            spdlog::info("{} {}| Удалено старое меню {}", query->from->username, query->from->id, query->message->messageId);
            return;
        }
        if (query->data == "Назад" && UserState(bd, query->from->id) > START) setUserState(bd, query->from->id, START);
        switch (UserState(bd, query->from->id)) { // Статус пользователя (используется для дерева диалогов), сейчас стоит заглушка
            case REGISTRATION:
                if (query->data == "Далее") {
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId,
                        "В новой версии бота появились:\n"
                        "• Удаление вотермарок\n"
                        "• Быстрая загрузка\n"
                        "• Возможность выбора интервала лекций\n"
                        "• Подписки на предметы\n"
                        "• Уведомления об изменённых материалах\n"
                        "• Альтернативный способ загрузки"
                    );
                    bot.getApi().sendDocument(query->message->chat->id, getMediaIdFromDatabase(bd , "degree"));
                    InlineKeyboardMarkup::Ptr keyboard = RowKeyboard({"Принять", "Отклонить"});
                    bot.getApi().sendAnimation(query->message->chat->id, getMediaIdFromDatabase(bd , "agreement"), 0, 0, 0, "",
                        "Перед началом работы с ботом, примите пользовательское соглашение", nullptr, keyboard
                    );
                }
                if (query->data == "Назад") {
                    deleteMessageIfExists(bot, query->message->chat->id, query->message->messageId);
                    InlineKeyboardMarkup::Ptr keyboard = RowKeyboard({"Принять", "Отклонить"});
                    bot.getApi().sendAnimation(query->message->chat->id, getMediaIdFromDatabase(bd , "agreement2"), 0, 0, 0, "",
                        "Я не пущу вас, пока не примите уже наконец пользовательское соглашение", nullptr, keyboard
                    );
                }
                if (query->data == "Принять") {
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard({"Успех"});
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "success"), "Вы приняли пользовательское соглашение"
                );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                    //setUserStatus(query->from->id, 1)  // ставим статус
                    answerCallback("[[A Great Deal]]");
                }
                if (query->data == "Отклонить") {
                    InlineKeyboardMarkup::Ptr keyboard = RowKeyboard({"Назад"});
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "refuse"), "ƪ(˘⌣˘)ʃ"
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
                
                if (query->data == "Успех") {
                    vector<string> buttons = getGroups(bd);
                    buttons.push_back("Другая");
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "branch"), "В новой версии открываются филиалы.\n"
                        "Теперь вы можете выбрать свою группу, чтобы иметь материалы по вашей учебной программе"
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
                if (query->data == "Другая") {
                    InlineKeyboardMarkup::Ptr keyboard = RowKeyboardExtended({{"Назад", "Успех"}});
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "cowork"), "Если вашей группы нет, вы можете присоединиться к одной из существующих, "
                        "учебный план которой наиболее близок к вашему.\n"
                        "Вы можете открыть филиал своей группы если найдётся желающий покрывать разницу "
                        "в учебных планах своими лекциями и семинарами\n\n"
                        "К этой работе предъявляются следующие требования:\n"
                        "• Материал должен быть выполнен на электронном носителе\n"
                        "• Пропускать лекции и семинары нельзя (в случае болезни стоит переписать у тех кто посетил)\n"
                        "• Выгружать материалы в хронологическом порядке и в формате .pdf по одной лекции по мере их появления\n\n"
                        "Владельцы филиалов имеют бесплатный доступ к платным функциям бота\n"
                        "Всех желающих готов ввести в курс дела, обращайтесь ко мне @Rozmusel\n"
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
                if (query->data.starts_with("СМ7-5")) {
                    setUserGroup(bd, query->from->id, query->data.c_str());  // добавляет пользователю выбнанную группу
                    setUserState(bd, query->from->id, 1);  // ставим статус общего меню с файлами
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "freedom"),
                        "Поздравляю, вы получили доступ ко всем материалам.\n"
                        "Чтобы попасть в основное меню, используйте /start\n"
                        "Настоятельно рекомендуется ознакомиться с репозиторием проекта: https://github.com/Rozmusel/Black_box\n"
                        "На главной странице вы найдёте описание всех новых функций, а также, если вы обнаружите неисправность, сообщите о ней во вкладке Issues.",
                        "HTML"
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId);
                    answerCallback("Воздух потрескивает от свободы");
                }
            break;
            case START:
                if (query->data == "Лекции") {
                    setUserState(bd, query->from->id, LECTURE);
                    vector<pair<string,string>> buttons = getSubjectsByGroup(bd, getGroupName(bd, query->from->id), 0);
                    buttons.push_back({"Назад", "Назад"});
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите лекцию", "", keyboard);
                }
                if (query->data == "Семинары") {
                    setUserState(bd, query->from->id, SEMINAR);
                    vector<pair<string,string>> buttons = getSubjectsByGroup(bd, getGroupName(bd, query->from->id), 1);
                    buttons.push_back({"Назад", "Назад"});
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите семинар", "", keyboard);
                }
                if (query->data == "Настройки") {
                    setUserState(bd, query->from->id, SETTINGS);
                    vector<string> buttons;
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        buttons.push_back(UserAlternativeDownload(bd, query->from->id) ? "✅ Альтернативная загрузка" : "⬜ Альтернативная загрузка");
                        buttons.push_back(UserSubscription(bd, query->from->id) ? "✅ Подписка" : "⬜ Подписка");
                        buttons.push_back(UserNotification(bd, query->from->id) ? "✅ Уведомления" : "⬜ Уведомления");
                    }
                    buttons.push_back("Филиалы");
                    buttons.push_back("Отзывы");
                    string text = "Пользователь: @" + query->from->username + "\n";
                    buttons.push_back("Премиум");
                    buttons.push_back("Назад");
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        text += "Доступ: Премиум\n";
                    } else {
                        text += "Доступ: Обычный\n";
                    }
                    if (getUserFolder(bd, query->from->id).empty() == false) {
                        text += "\nПапка c вашими загруженными файлами: " + getUserFolder(bd, query->from->id);
                    }
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "peter"), text
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
                if (query->data == "Архив"){
                    setUserState(bd, query->from->id, ARCHIVE);
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard({"Семестр 3", "Семестр 4", "Назад"});
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите архивный семестр", "", keyboard);
                }
                if (query->data == "Администраторская") {
                    setUserState(bd, query->from->id, ADMINISTRATION);
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard({"Удалить последний файл", "Логи", "Назад"});
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "admin"), "Панель управления ботом"
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
                if (query->data == "Назад") {
                    vector<string> buttons = {"Лекции", "Семинары", "Архив", "Настройки"};
                    if (UserAccess(bd, query->message->chat->id) == ADMIN) buttons.push_back("Администраторская");    // isUserAdmin(message->from->id)
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    InputMediaPhoto::Ptr media = MessageMedia(
                        getMediaIdFromDatabase(bd , "fire_start"), "Выберите опцию"
                    );
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
            break;
            case SEMINAR:
            case LECTURE:
            {
            answerCallback();
            const bool isLecture = UserState(bd, query->from->id) == LECTURE;
            const int8_t fileType = isLecture ? 0 : 1;
            const string subjectType = isLecture ? "лекция" : "семинар";
            const string subjectTypePlural = isLecture ? "лекции" : "семинары";
            const string subjectTypePluralTitle = isLecture ? "Лекции" : "Семинары";
            if (query->data == "subscribe" || query->data == "unsubscribe") {
                if (UserAccess(bd, query->from->id) < PREMIUM ||
                    (query->data == "subscribe" && !UserSubscription(bd, query->from->id))) {
                    answerCallback("Сначала включите подписку в настройках");
                    return;
                }
                const size_t firstArrow = query->message->caption.find("->");
                const size_t lastArrow = query->message->caption.rfind("->");
                if (firstArrow == string::npos || firstArrow == lastArrow)
                    throw runtime_error("Invalid subject caption");
                const string subjectName = query->message->caption.substr(firstArrow + 2, lastArrow - firstArrow - 2);
                const string groupName = query->message->caption.substr(lastArrow + 2);
                const bool enabled = UserSubjectSubscription(bd, query->from->id, subjectName, groupName, fileType) == 1;
                setSubjectSubscription(bd, query->from->id, subjectName, groupName, fileType, !enabled);
                answerCallback(!enabled ? "Подписка оформлена" : "Подписка отменена");
                return;
            }
            if (query->data.starts_with("list:")){
                string subject_name = query->data.substr(5, query->data.find(':', 5) - 5);
                string group_name = query->data.substr(query->data.rfind(':') + 1);
                int8_t count = getFileCount(bd, subject_name, fileType, group_name);
                vector<pair<string,string>> buttons;
                if (UserAccess(bd, query->message->chat->id) >= PREMIUM)
                    buttons.push_back({"⬜ Интервал " + subjectTypePlural, "interval_mode"});
                for (int8_t i = 1; i <= count; i++) {
                    buttons.push_back({subject_name + " " + subjectType + " " + to_string(i), "download:" + to_string(i)});
                }
                if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                    buttons.push_back({"Все " + subjectTypePlural, "all"});
                }
                if (UserAccess(bd, query->message->chat->id) >= PREMIUM && UserSubscription(bd, query->from->id)) {
                    buttons.push_back({
                        UserSubjectSubscription(bd, query->from->id, subject_name, group_name, fileType)
                            ? "Отписаться"
                            : "Подписаться",
                        UserSubjectSubscription(bd, query->from->id, subject_name, group_name, fileType)
                            ? "unsubscribe"
                            : "subscribe"});
                }
                buttons.push_back({"Назад", "Назад"});
                InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                string text = subjectType + "->" + subject_name + "->" + group_name;
                bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
            }
            if (query->data.starts_with("download:")) {
                string subject_type = query->message->caption.substr(0, query->message->caption.find("->"));
                string subject_name = query->message->caption.substr(query->message->caption.find("->") + 2, query->message->caption.rfind("->") - query->message->caption.find("->") - 2);
                string group_name = query->message->caption.substr(query->message->caption.rfind("->") + 2);
                int8_t count = stoi(query->data.substr(9));
                if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                    if (UserAlternativeDownload(bd, query->from->id)) {
                        string filePath = getFilePath(bd, subject_name, fileType, count, group_name);
                        string dir = getUsername(bd, query->from->id).empty() ? to_string(query->from->id) : getUsername(bd, query->from->id);
                        string YaPath = "app:/" + dir + "/" + group_name + " " + subject_name + " " + subject_type + " " + to_string(count) + ".pdf";
                        string publicLink = uploadFileToYandexDisk(YaToken, filePath, YaPath);
                        bot.getApi().sendMessage(query->message->chat->id, "Файл доступен по ссылке: " + publicLink);
                        if (!publicLink.empty()){
                            recordDownloadedFile(bd, query->message->chat->id, subject_name, group_name, fileType, count);
                            user_logs->info("{}| Получил ссылку {} {} {}", query->from->username.c_str(), subject_name, subject_type, count);
                        } else {
                            bot.getApi().sendMessage(query->message->chat->id, "Не удалось загрузить файл на Яндекс.Диск");
                            spdlog::error("Ошибка загрузки файла на Яндекс.Диск: {}", filePath);
                            user_logs->error("{}| Не удалось загрузить файл на Яндекс.Диск {} {} {}", query->from->username.c_str(), subject_name, subject_type, count);
                        }
                    } else {
                        string fileId = getFileId(bd, subject_name, fileType, count, group_name);
                        auto sentMessage = bot.getApi().sendDocument(query->message->chat->id, fileId);
                        if (sentMessage->document != nullptr){
                            recordDownloadedFile(bd, query->message->chat->id, subject_name, group_name, fileType, count);
                            user_logs->info("{}| Скачал файл {} {} {}", query->from->username.c_str(), subject_name, subject_type, count);
                        } else {
                            bot.getApi().sendMessage(query->message->chat->id, "Не удалось отправить файл");
                            spdlog::error("Ошибка отправки файла: {}", fileId);
                            user_logs->error("{}| Не удалось отправить файл {} {} {}", query->from->username.c_str(), subject_name, subject_type, count);
                        }
                    }
                } else {
                    answerCallback();
                    bot.getApi().sendMessage(query->message->chat->id, "Файл будет отправлен через 5 минут");
                    const int64_t scheduledAt = std::chrono::duration_cast<std::chrono::minutes>(std::chrono::system_clock::now().time_since_epoch()).count() + 5;
                    string path = getFilePath(bd, subject_name, fileType, count, group_name);
                    WatermarkTask task{
                        query->message->chat->id,
                        path,
                        "temp/" + path,
                        scheduledAt
                    };
                    {
                        std::lock_guard<std::mutex> lock(g_watermarkMutex);
                        g_watermarkTasks.push(std::move(task));
                    }
                    g_watermarkCondition.notify_one();
                }
            }
            if (query->data == "all") {
                if (UserAccess(bd, query->message->chat->id) < PREMIUM) {
                    bot.getApi().sendMessage(query->message->chat->id, "Функция не доступна");
                    return;
                }
                string subject_type = query->message->caption.substr(0, query->message->caption.find("->"));
                string subject_name = query->message->caption.substr(query->message->caption.find("->") + 2, query->message->caption.rfind("->") - query->message->caption.find("->") - 2);
                string group_name = query->message->caption.substr(query->message->caption.rfind("->") + 2);
                int8_t count = getFileCount(bd, subject_name, fileType, group_name);
                if (count <= 1) {
                    bot.getApi().sendMessage(query->message->chat->id, "Недостаточно " + subjectTypePlural + " для объединения");
                    return;
                }
                vector<string> files;
                for (int8_t i = 1; i <= count; i++) {
                    files.push_back(getFilePath(bd, subject_name, fileType, i, group_name));
                }
                const int64_t outputId = std::chrono::steady_clock::now().time_since_epoch().count();
                const string filePath = "temp/merge_" + to_string(query->from->id) + "_" + to_string(outputId) + ".pdf";
                const string username = getUsername(bd, query->from->id);
                MergeTask task{
                    query->message->chat->id,
                    query->from->username,
                    subject_name,
                    subject_type,
                    subjectTypePluralTitle,
                    group_name,
                    username.empty() ? to_string(query->from->id) : username,
                    filePath,
                    std::move(files),
                    fileType,
                    1,
                    count,
                    UserAlternativeDownload(bd, query->from->id) != 0
                };
                {
                    std::lock_guard<std::mutex> lock(g_mergeMutex);
                    g_mergeTasks.push(std::move(task));
                }
                g_mergeCondition.notify_one();
                bot.getApi().sendMessage(query->message->chat->id, "Файл собирается");
            }
            if (query->data == "interval_mode") {
                if (UserAccess(bd, query->message->chat->id) < PREMIUM) {
                    bot.getApi().sendMessage(query->message->chat->id, "Функция не доступна");
                    return;
                }
                string subject_type = query->message->caption.substr(0, query->message->caption.find("->"));
                string subject_name = query->message->caption.substr(query->message->caption.find("->") + 2, query->message->caption.rfind("->") - query->message->caption.find("->") - 2);
                string group_name = query->message->caption.substr(query->message->caption.rfind("->") + 2);
                int8_t count = getFileCount(bd, subject_name, fileType, group_name);
                vector<pair<string,string>> buttons;
                string callback_data = "list:" + subject_name + ":" + to_string(fileType) + ":" + group_name;
                buttons.push_back({"✅ Интервал " + subjectTypePlural, callback_data});
                for (int8_t i = 1; i <= count; i++) {
                    buttons.push_back({subject_name + " " + subject_type + " " + to_string(i), "interval:" + to_string(i)});
                }
                    buttons.push_back({"Все " + subjectTypePlural, "all"});
                buttons.push_back({"Назад", "Назад"});
                InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                string text = subjectType + "->" + subject_name + "->" + group_name;
                bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
            }
            if (query->data.starts_with("interval:")) {
                if (UserAccess(bd, query->message->chat->id) < PREMIUM) {
                    bot.getApi().sendMessage(query->message->chat->id, "Функция не доступна");
                    return;
                }
                string subject_type = query->message->caption.substr(0, query->message->caption.find("->"));
                string subject_name = query->message->caption.substr(query->message->caption.find("->") + 2, query->message->caption.rfind("->") - query->message->caption.find("->") - 2);
                string group_name = query->message->caption.substr(query->message->caption.rfind("->") + 2);
                int8_t count = getFileCount(bd, subject_name, fileType, group_name);
                int8_t first, second;
                vector<pair<string,string>> buttons;
                string callback_data = "list:" + subject_name + ":" + to_string(fileType) + ":" + group_name;
                buttons.push_back({"✅ Интервал " + subjectTypePlural, callback_data});
                if (query->data.find("->") == string::npos) {
                    int8_t c = stoi(query->data.substr(query->data.find(":") + 1));
                    for (int8_t i = 1; i <= count; i++) {
                        if (i < c) {
                            buttons.push_back({"❌ " + subject_name + " " + subject_type + " " + to_string(i) + " ❌", "interval:" + to_string(i) });
                        } else if (i == c) {
                            buttons.push_back({"❌ " + subject_name + " " + subject_type + " " + to_string(i) + " ❌", "interval:" + to_string(c) + "->" + to_string(i)});
                        } else {
                            buttons.push_back({subject_name + " " + subject_type + " " + to_string(i), "interval:" + to_string(c) + "->" + to_string(i)});
                        }
                    }
                    buttons.push_back({"Все " + subjectTypePlural, "all"});
                buttons.push_back({"Назад", "Назад"});
                InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                string text = subjectType + "->" + subject_name + "->" + group_name;
                bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
                return;
                }
                first = stoi(query->data.substr(query->data.find(":") + 1, query->data.find("->") - query->data.find(":")));
                second = stoi(query->data.substr(query->data.find("->") + 2));
                if (first == second) {
                    answerCallback("Вы выбрали один и тот же файл");
                    return;
                }
                vector<string> files;
                for (int8_t i = first; i <= second; i++) {
                    files.push_back(getFilePath(bd, subject_name, fileType, i, group_name));
                }
                const int64_t outputId = std::chrono::steady_clock::now().time_since_epoch().count();
                const string filePath = "temp/merge_" + to_string(query->from->id) + "_" + to_string(outputId) + ".pdf";
                const string username = getUsername(bd, query->from->id);
                MergeTask task{
                    query->message->chat->id,
                    query->from->username,
                    subject_name,
                    subject_type,
                    subjectTypePluralTitle,
                    group_name,
                    username.empty() ? to_string(query->from->id) : username,
                    filePath,
                    std::move(files),
                    fileType,
                    first,
                    second,
                    UserAlternativeDownload(bd, query->from->id) != 0
                };
                {
                    std::lock_guard<std::mutex> lock(g_mergeMutex);
                    g_mergeTasks.push(std::move(task));
                }
                g_mergeCondition.notify_one();
                bot.getApi().sendMessage(query->message->chat->id, "Файл собирается");
                
            }
            }
            break;
            case SETTINGS:
                if (query->data == "Филиалы") {
                    string text;
                    vector<string> buttons = getGroups(bd);
                    buttons.push_back("Назад");
                    if (UserAccess(bd, query->message->chat->id) <= PREMIUM) {
                        text = "Выберите филиал, к которому хотите присоединиться. Если вашей группы нет, но есть желающий покрывать разницу в программе, обратитесь ко мне @Rozmusel";
                    } else {
                        buttons.erase(remove(buttons.begin(), buttons.end(), getGroupName(bd, query->from->id)), buttons.end());
                        text = "Здесь вы можете управлять списком предметов в своём филиале. Предметы, которые вы загрузили, появятся в списке вашей группы автоматически. Если вы хотите добавить предметы из другой группы, зайдите в гурппу и нажмите на предмет";
                    }
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
                }
                if (query->data.starts_with("СМ7-5")) {
                    string text;
                    if(UserAccess(bd, query->message->chat->id) <= PREMIUM) {
                        setUserGroup(bd, query->from->id, query->data.c_str());
                        answerCallback("Вы присоединились к филиалу " + query->data);
                    } else {
                        vector<pair<string,string>> buttons = compareGroupsBySubjects(bd, getGroupName(bd, query->from->id), query->data);
                        if (buttons.empty()) {
                            text = "В этом филиале пока нет предметов";
                        } else {
                            text = "Выберите предмет, чтобы добавить";
                        }
                        buttons.push_back({"Назад", "Назад"});
                        InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                        bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
                    }
                }
                if (query->data.starts_with("delete") || query->data.starts_with("insert")) {
                    if (UserAccess(bd, query->message->chat->id) < ADMIN) {
                        answerCallback("Функция не доступна");
                        return;
                    }
                    executeCallback(bd, query->data);
                    size_t end = query->data.rfind(':');
                    size_t start = query->data.rfind(':', end - 1);
                    string group_name = query->data.substr(start + 1, end - start - 1);
                    vector<pair<string,string>> buttons = compareGroupsBySubjects(bd, getGroupName(bd, query->from->id), group_name);
                    buttons.push_back({"Назад", "Назад"});
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите предмет, чтобы добавить", "", keyboard);
                }
                if (query->data == "Отзывы") {
                    setUserState(bd, query->message->chat->id, FEEDBACK);
                    vector<string> buttons = {"Назад"};
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    bot.getApi().editMessageMedia(MessageMedia(
                        getMediaIdFromDatabase(bd , "feedback"), "Напишите свой отзыв и отправьте сообщение. Я буду рад услышать конструктивную критику"
                    ), query->message->chat->id, query->message->messageId, "", keyboard);
                }
                if (query->data.find("Альтернативная загрузка") != string::npos) {
                    changeUserAlternativeDownload(bd, query->from->id);
                    if (getUserFolder(bd, query->from->id).empty() == true && UserAlternativeDownload(bd, query->from->id)) {
                        string username = "app:/" + (getUsername(bd, query->from->id).starts_with("@") ? getUsername(bd, query->from->id) : to_string(query->from->id));
                        setUserFolder(bd, query->from->id, publishFolder(YaToken, username));
                    }
                    vector<string> buttons;
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        buttons.push_back(UserAlternativeDownload(bd, query->from->id) ? "✅ Альтернативная загрузка" : "⬜ Альтернативная загрузка");
                        buttons.push_back(UserSubscription(bd, query->from->id) ? "✅ Подписка" : "⬜ Подписка");
                        buttons.push_back(UserNotification(bd, query->from->id) ? "✅ Уведомления" : "⬜ Уведомления");
                    }
                    buttons.push_back("Филиалы");
                    buttons.push_back("Отзывы");
                    string text = "Пользователь: @" + query->from->username + "\n";
                    buttons.push_back("Премиум");
                    buttons.push_back("Назад");

                    if (getUserFolder(bd, query->from->id).empty() == false) {if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        text += "Доступ: Премиум\n";
                    } else {
                        text += "Доступ: Обычный\n";
                    }
                        text += "\nПапка c вашими загруженными файлами: " + getUserFolder(bd, query->from->id);
                    }
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
                }
                if (query->data.find("Подписка") != string::npos) {
                    if (UserAccess(bd, query->message->chat->id) < PREMIUM) {
                        answerCallback("Функция не доступна");
                        return;
                    }
                    changeUserSubscription(bd, query->from->id);
                    vector<string> buttons;
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        buttons.push_back(UserAlternativeDownload(bd, query->from->id) ? "✅ Альтернативная загрузка" : "⬜ Альтернативная загрузка");
                        buttons.push_back(UserSubscription(bd, query->from->id) ? "✅ Подписка" : "⬜ Подписка");
                        buttons.push_back(UserNotification(bd, query->from->id) ? "✅ Уведомления" : "⬜ Уведомления");
                    }
                    buttons.push_back("Филиалы");
                    buttons.push_back("Отзывы");
                    string text = "Пользователь: @" + query->from->username + "\n";
                    buttons.push_back("Премиум");
                    buttons.push_back("Назад");
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        text += "Доступ: Премиум\n";
                    } else {
                        text += "Доступ: Обычный\n";
                    }
                    if (getUserFolder(bd, query->from->id).empty() == false) {
                        text += "\nПапка c вашими загруженными файлами: " + getUserFolder(bd, query->from->id);
                    }
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
                }
                if (query->data.find("Уведомления") != string::npos) {
                    if (UserAccess(bd, query->message->chat->id) < PREMIUM) {
                        answerCallback("Функция не доступна");
                        return;
                    }
                    changeUserNotification(bd, query->from->id);
                    vector<string> buttons;
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        buttons.push_back(UserAlternativeDownload(bd, query->from->id) ? "✅ Альтернативная загрузка" : "⬜ Альтернативная загрузка");
                        buttons.push_back(UserSubscription(bd, query->from->id) ? "✅ Подписка" : "⬜ Подписка");
                        buttons.push_back(UserNotification(bd, query->from->id) ? "✅ Уведомления" : "⬜ Уведомления");
                    }
                    buttons.push_back("Филиалы");
                    buttons.push_back("Отзывы");
                    string text = "Пользователь: @" + query->from->username + "\n";
                    buttons.push_back("Премиум");
                    buttons.push_back("Назад");
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        text += "Доступ: Премиум\n";
                    } else {
                        text += "Доступ: Обычный\n";
                    }
                    if (getUserFolder(bd, query->from->id).empty() == false) {
                        text += "\nПапка c вашими загруженными файлами: " + getUserFolder(bd, query->from->id);
                    }
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, text, "", keyboard);
                }
                if (query->data == "Премиум") {
                    vector<string> buttons;
                    string text;
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        buttons.push_back("Назад");
                        text = "Вам доступны все платные функции бота:\n";
                    } else {
                        buttons.push_back("💵 Оплатить 300₽");
                        buttons.push_back("Назад");
                        text = "Премиум подписка открывает доступ ко всем платным функциям бота на текущий семестр (до конца 2026 года):\n";
                    }
                    text += "• Удаление вотермарок\n"
                        "• Быстрая загрузка\n"
                        "• Возможность выбора интервала лекций\n"
                        "• Подписки на предметы\n"
                        "• Уведомления об изменённых материалах\n"
                        "• Альтернативный способ загрузки";
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
                    auto media = MessageMedia(getMediaIdFromDatabase(bd , "premium"), text);
                    bot.getApi().editMessageMedia(media, query->message->chat->id, query->message->messageId, "", keyboard);
                }
                if (query->data == "💵 Оплатить 300₽") {
                    if (UserAccess(bd, query->message->chat->id) >= PREMIUM) {
                        answerCallback("Вы уже приобрели премиум подписку");
                        return;
                    }
                    auto price = make_shared<LabeledPrice>();
                    price->label = "Премиум подписка на Black box";
                    price->amount = PRICE;


                    const string providerData = R"({"receipt":{"items":[{"description":"Премиум-доступ","quantity":"1.00","amount":{"value":"300.00","currency":"RUB"},"vat_code":1,"payment_mode":"full_payment","payment_subject":"service"}]}})";
                    bot.getApi().sendInvoice(
                        query->message->chat->id,
                        "Премиум-доступ Black box",
                        "Доступ ко всем платным функциям бота в текущем семестре (до конца 2026 года)",
                        "premium_2026",
                        providerToken,
                        "RUB",
                        {price},
                        providerData,
                        "",
                        0, 0, 0,
                        false, // needName
                        false, // needPhoneNumber
                        true,  // needEmail
                        false, // needShippingAddress
                        false, // sendPhoneNumberToProvider
                        true   // sendEmailToProvider
                    );
                    answerCallback();
                    return;
                }
            break;
            case ARCHIVE:
            if(query->data == "Семестр 3") {
                bot.getApi().sendDocument(query->message->chat->id, getMediaIdFromDatabase(bd , "sem3"), "application/pdf");
            }
            if(query->data == "Семестр 4") {
                bot.getApi().sendDocument(query->message->chat->id, getMediaIdFromDatabase(bd , "sem4"), "application/pdf");
            }
            case ADMINISTRATION:
                if (query->data == "Удалить последний файл") {
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended({{"Лекции", "Del:Lecture"}, {"Семинары", "Del:Seminar"}, {"Назад", "Назад"}});
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите тип файла для удаления", "", keyboard);
                }
                if (query->data.starts_with("Del:")) {
                    vector<pair<string,string>> buttons = delSubjectsByFiles(bd, query->data.substr(4), getGroupName(bd, query->from->id));
                    buttons.push_back({"Назад", "Назад"});
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите предмет последняя запись которого будет удалена", "", keyboard);
                }
                if (query->data.starts_with("delete:")) {
                    deleteLastSubject(bd, query->data.substr(7));
                    size_t end = query->data.rfind(':');
                    size_t start = query->data.rfind(':', end - 1);
                    vector<pair<string,string>> buttons = delSubjectsByFiles(bd, query->data.substr(start + 1, end - start - 1), getGroupName(bd, query->from->id));
                    buttons.push_back({"Назад", "Назад"});
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboardExtended(buttons);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите предмет последняя запись которого будет удалена", "", keyboard);
                }
                if (query->data == "Логи") {
                    vector<string> butt = {"Полные логи", "Пользовательский лог", "Назад"};
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(butt);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите лог для просмотра", "", keyboard);
                }
                if (query->data == "Полные логи") {
                    user_logs->info("{}| Полные логи", query->from->username);
                    spdlog::default_logger()->flush();
                    SendDocumentViaLocalServer("http://127.0.0.1:8081", token,
                                               query->message->chat->id,
                                               "logs/logs.txt", "text/plain");
                }
                if (query->data == "Пользовательский лог") {
                    vector<string> butt = {"Сегодня", "Вчера", "Неделя", "Назад"};
                    InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(butt);
                    bot.getApi().editMessageCaption(query->message->chat->id, query->message->messageId, "Выберите период для просмотра пользовательского лога", "", keyboard);
                }
                if (query->data == "Сегодня") {
                    user_logs->info("{}| Сегодняшний лог", query->from->username);
                    user_logs->flush();
                    string filePath = "logs/users/users_" + stringDate(0) + ".txt";
                    if (!fs::exists(fs::u8path(filePath))) {
                        bot.getApi().sendMessage(query->message->chat->id, "Пользовательский лог за сегодня ещё не создан");
                        answerCallback();
                        return;
                    }
                    SendDocumentViaLocalServer("http://127.0.0.1:8081", token,
                                               query->message->chat->id,
                                               filePath, "text/plain");
                }
                if (query->data == "Вчера") {
                    user_logs->info("{}| Вчерашний лог", query->from->username);
                    user_logs->flush();
                    string filePath = "logs/users/users_" + stringDate(-24) + ".txt";
                    if (!fs::exists(fs::u8path(filePath))) {
                        bot.getApi().sendMessage(query->message->chat->id, "Пользовательский лог за вчера не найден");
                        answerCallback();
                        return;
                    }
                    SendDocumentViaLocalServer("http://127.0.0.1:8081", token,
                                               query->message->chat->id,
                                               filePath, "text/plain");
                }
                if (query->data == "Неделя") {
                    user_logs->info("{}| Недельный лог", query->from->username);
                    user_logs->flush();
                    for (int i = 0; i < 7; i++) {
                        string filePath = "logs/users/users_" + stringDate(-24 * (i + 1)) + ".txt";
                        if (!fs::exists(fs::u8path(filePath))) {
                            bot.getApi().sendMessage(query->message->chat->id, "Пользовательский лог за " + stringDate(-24 * (i + 1)) + " не найден");
                            continue;
                        }
                        SendDocumentViaLocalServer("http://127.0.0.1:8081", token,
                                                   query->message->chat->id,
                                                   filePath, "text/plain");
                    }
                }
            break;
        }
        answerCallback();
    }
    catch (const exception &error) {
        const string errorText = "Ошибка callback-запроса от " +
            query->from->username + "-" + to_string(query->from->id) +
            ":\n" + error.what();
        spdlog::error(errorText);
        DeadHand(bot, deadHandChatId, errorText);
        if (!callbackAnswered) {
            try {
                answerCallback("Возникла ошибка, попробуйте позже");
            }
            catch (const exception& callbackError) {
                spdlog::warn("Не удалось подтвердить callback после ошибки: {}", callbackError.what());
            }
        }
    } });
    bot.getEvents().onCommand("start", [&bot, &bd, deadHandChatId] (Message::Ptr message) { // Стартовое меню
        try {
            spdlog::info("{} {}| Стартовое меню", message->from->username, message->from->id);
            if (UserState(bd, message->from->id) == REGISTRATION)
                return;
            vector<string> buttons = {"Лекции", "Семинары", "Архив", "Настройки"};
            if (UserAccess(bd, message->chat->id) == ADMIN)
                buttons.push_back("Администраторская");
            InlineKeyboardMarkup::Ptr keyboard = ColKeyboard(buttons);
            auto msg = bot.getApi().sendPhoto(message->chat->id, getMediaIdFromDatabase(bd, "fire_start"),
                                   "Выберите опцию",
                                   nullptr, keyboard, "Markdown");
            if (getLastMenuMessageId(bd, message->from->id) != 0)
                deleteMessageIfExists(bot, message->chat->id, getLastMenuMessageId(bd, message->from->id));
            deleteMessageIfExists(bot, message->chat->id, message->messageId);
            setLastMenuMessageId(bd, message->from->id, msg->messageId);
            setUserState(bd, message->from->id, START);
        }
        catch (const exception& error) {
            const string errorText = "Ошибка стартового меню для пользователя " +
                message->from->username + "-" + to_string(message->from->id) +
                ":\n" + error.what();
            spdlog::error(errorText);
            DeadHand(bot, deadHandChatId, errorText);
        }
    });

    bot.getEvents().onPreCheckoutQuery(
        [&bot, &bd](PreCheckoutQuery::Ptr checkout)
        {
            bool valid =
                checkout->invoicePayload == "premium_2026" &&
                checkout->currency == "RUB" &&
                checkout->totalAmount == PRICE &&
                UserAccess(bd, checkout->from->id) < PREMIUM;

            bot.getApi().answerPreCheckoutQuery(
                checkout->id,
                valid,
                valid
                    ? ""
                    : "Невозможно обработать платёж"
            );
            spdlog::info("{} {}| Предварительный запрос оплаты состояние = {}", checkout->from->username, checkout->from->id, valid);
        }
    );

    bot.getEvents().onSuccessfulPayment([&bd, &bot, &user_logs](Message::Ptr message, SuccessfulPayment::Ptr payment)
                                        {
            spdlog::info("{} {}| Успешная оплата: user={} {}, telegram_id={}, provider_id={}", message->from->username, message->from->id, message->from->username, message->from->id, payment->telegramPaymentChargeId, payment->providerPaymentChargeId);
            if (payment->invoicePayload != "premium_2026" ||
                payment->currency != "RUB" ||
                payment->totalAmount != PRICE) {
                return;
            }
            user_logs->info("{}| Успешная оплата", getUsername(bd, message->from->id));
            setUserAccess(bd, message->from->id, PREMIUM);
            setProviderData(bd, message->from->id,
                payment->providerPaymentChargeId);
            string text = "Вам доступны все платные функции бота:\n"
                "• Удаление вотермарок\n"
                "• Быстрая загрузка\n"
                "• Возможность выбора интервала лекций\n"
                "• Подписки на предметы\n"
                "• Уведомления об изменённых материалах\n"
                "• Альтернативный способ загрузки";
            InlineKeyboardMarkup::Ptr keyboard = ColKeyboard({"Назад"});
            auto media = MessageMedia(getMediaIdFromDatabase(bd , "premium"), text);
            bot.getApi().editMessageMedia(media, message->chat->id, getLastMenuMessageId(bd, message->from->id), "", keyboard);
            });

    std::signal(SIGINT, handleShutdownSignal);
    std::signal(SIGTERM, handleShutdownSignal);
#ifdef SIGBREAK
    std::signal(SIGBREAK, handleShutdownSignal);
#endif

    try
    {
        spdlog::info("{} успешно запущен", bot.getApi().getMe()->username.c_str());
        bot.getApi().deleteWebhook();

        TgLongPoll longPoll(bot);
        while (!g_stopRequested.load(std::memory_order_acquire))
        {
            spdlog::trace("Long poll started");
            longPoll.start();
            if (g_stopRequested.load(std::memory_order_acquire)) {
                spdlog::info("Получен сигнал завершения работы");
                spdlog::default_logger()->flush();
                break;
            }
        }
    }
    catch (const exception &error)
    {
        const string errorText = "Критическая ошибка long poll:\n" + string(error.what());
        spdlog::critical(errorText);
        DeadHand(bot, deadHandChatId, errorText);
        g_stopRequested.store(true, std::memory_order_release);
        g_shutdownCondition.notify_all();
    }

    g_watermarkCondition.notify_all();
    g_mergeCondition.notify_all();
    if (watermarkWorker.joinable())
        watermarkWorker.join();

    if (mergeWorker.joinable())
        mergeWorker.join();

    if (delayedFiles.joinable()) {
        g_shutdownCondition.notify_all();
        delayedFiles.join();
    }

    spdlog::info("Программа завершила работу");
    spdlog::default_logger()->flush();

    return 0;
}

