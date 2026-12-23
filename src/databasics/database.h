#pragma once

#include <SQLiteCpp/SQLiteCpp.h>

using namespace std;
using namespace SQLite;

class subject {
    public:
    string name;
    int8_t type;
    int8_t count;

    void insert(Database &bd, string file_path, string file_id, string group_name);
    void update(Database &bd, string file_id, string file_path, string group_name);

    subject(Database &bd, string file_name, string group_name);
};

string getMediaIdFromDatabase(Database &db, const string& name);

int UserState(Database &db, int64_t chat_id);
void setUserState(Database &db, int64_t chat_id, int8_t state);
int UserAccess(Database &db, int64_t chat_id);
void setUserGroup(Database &db, int64_t chat_id, const string& group);
void initDB(Database &db);
int8_t getFileCount(Database &db, const string& name, int8_t type, const string& group_name);
string getGroupName(Database &db, int64_t chat_id);
void addGroupSubject(Database &db, const string& name, int64_t type, const string& group_name);
vector<string> getGroups(Database &db);
vector<pair<string,string>> getSubjectsByGroup(Database &db, const string& group_name, int8_t type);
vector<pair<string,string>> compareGroupsBySubjects(Database &db, const string& main_group, const string& side_group);
string checkId(Database &db, int64_t chat_id);
void executeCallback(Database &db, const string& callback_data);
vector<pair<string,string>> delSubjectsByFiles(Database &db, const string& type, const string& group_name);
void deleteLastSubject(Database &db, const string& subject_name);
string getFileId(Database &db, const string& name, int8_t type, int8_t count, const string& group_name);
int UserAlternativeDownload(Database &db, int64_t chat_id);
vector<pair<int64_t,string>> getDelayedFiles(Database &db, int limit);
void deleteDelayedFile(Database &db, int64_t chat_id, const string& file_path);
string getFilePath(Database &db, const string& name, int8_t type, int8_t count, const string& group_name);
string getFileIdByPath(Database &db, const string& file_path);
void setDelayedFile(Database &db, int64_t chat_id, const string& file_path, int64_t scheduled_at);
int addUser(Database &db, int64_t chat_id, const string& username);
int64_t getLastMenuMessageId(Database &db, int64_t chat_id);
void setLastMenuMessageId(Database &db, int64_t chat_id, int64_t message_id);
void changeUserAlternativeDownload(Database &db, int64_t chat_id);
int getUserAlternativeDownload(Database &db, int64_t chat_id);
string getUsername(Database &db, int64_t chat_id);
void setUserFolder(Database &db, int64_t chat_id, const string& folder);
string getUserFolder(Database &db, int64_t chat_id);
void setUserAccess(Database &db, int64_t chat_id, int access);
void setProviderData(Database &db, int64_t chat_id, const string& provider_data);
int UserSubscription(Database &db, int64_t chat_id);
void changeUserSubscription(Database &db, int64_t chat_id);
int UserNotification(Database &db, int64_t chat_id);
void changeUserNotification(Database &db, int64_t chat_id);
int UserSubjectSubscription(Database &db, int64_t chat_id, const string& subject_name, const string& group_name, int8_t type);
void setSubjectSubscription(Database &db, int64_t chat_id, const string& subject_name, const string& group_name, int8_t type, bool enabled);
vector<int64_t> getSubjectSubscribers(Database &db, const string& subject_name, const string& group_name, int8_t type);
vector<int64_t> getFileNotificationRecipients(Database &db, const string& subject_name, const string& group_name, int8_t type, int8_t count);
void recordDownloadedFile(Database &db, int64_t chat_id, const string& subject_name, const string& group_name, int8_t type, int8_t count);
void recordDownloadedFileByPath(Database &db, int64_t chat_id, const string& file_path);
void deleteUser(Database &db, int64_t chat_id);