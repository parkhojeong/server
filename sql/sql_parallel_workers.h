#ifndef SQL_PARALLEL_WORKERS_H
#define SQL_PARALLEL_WORKERS_H

#include "mariadb.h"
#include "sql_class.h"
#include "mysqld.h"
#include "sql_error.h"

extern MYSQL_THD create_background_thd();
extern void destroy_background_thd(MYSQL_THD thd);
extern void *thd_attach_thd(MYSQL_THD thd);
extern void thd_detach_thd(void *save);

// PWT Parallel Worker Thread


/*
  Message Types
*/
class pwt_error_message
{
public:
  uint worker_errno;
  uint code;
  Sql_condition::enum_warning_level level;
  char *message;
};

class pwt_data_message
{
public:
  TABLE *tmp_table;
};


/*
  Event type. Inherits ilink so it can live in an I_List<pwt_queued_event>.
*/
class pwt_queued_event : public ilink
{
public:
    pwt_error_message   *error;
    pwt_data_message    *data;
};

class pwt_management;


#define WORKER_NAME                    "Parallel Worker"
#define WORKER_ID_LENGTH               3
#define WORKER_NAME_LENGTH             15
#define CONNECTION_NAME_THREAD         "For Thread ID"
#define CONNECTION_NAME_THREAD_LENGTH  13
#define THREAD_ID_LENGTH               20         // ull can occupy 20 chars

/*
  Parallel Worker Thread specific attributes
*/
class pwt_worker
{
public:
  THD             *thd;
  pwt_management  *manager;
  pthread_t       pthread;
  mysql_mutex_t   LOCK_worker;
  mysql_cond_t    COND_worker;
  char            conn_name[MAX_THREAD_NAME+1];
  /*
    This is displayed in information_schema.processlist.info
    Currently "Parallel Worker {1..N} For Thread M"
  */
  char            info[WORKER_NAME_LENGTH+
                       1+WORKER_ID_LENGTH+1+
                       CONNECTION_NAME_THREAD_LENGTH+
                       1+THREAD_ID_LENGTH+1];
  bool            joined;
  bool            finished;
  killed_state    killed;
  TABLE           *parallel_scan_job;
  /*
    Per-worker copy of the manager's first non-const source table, opened
    from the same TABLE_SHARE with in_use == this worker's thd. Gives the
    worker a private handler so it can scan concurrently with the other
    workers and the manager. Engines like InnoDB cache the THD pointer
    (m_user_thd) at open time, so a shared handler with a swapped in_use is
    not enough; each worker needs its own. Opened in init_parallel_workers,
    closed in the worker thread before its THD is destroyed.
  */
  TABLE           *scan_table;
};


/*
  Class to create, manage and eventually destroy a "team" of worker threads.
*/
class pwt_management : public Sql_alloc
{
public:
  pwt_worker        *workers;
  uint              nworkers;
  I_List<pwt_queued_event> parallel_messages;
  mysql_cond_t      COND_pwt_new_message;
  mysql_mutex_t     LOCK_pwt_manager;
  mysql_mutex_t     LOCK_pwt_thread;
  THD               *thd;
  JOIN              *join;
  /*
    Set under LOCK_pwt_thread when a worker fails to allocate a queued event.
    The manager surfaces a single ER_OUTOFMEMORY warning so the user sees
    that worker diagnostics were dropped instead of silently disappearing.
  */
  bool              messages_dropped;
  pwt_management():
    workers(nullptr),
    nworkers(0),
    messages_dropped(false)
    {}
  ~pwt_management()
  {
    if (workers)
      join_parallel_workers(current_thd, join);
  }
  bool init_parallel_workers(THD *thd, JOIN *join);
  void join_parallel_workers(THD *thd, JOIN *join);
  void free_queue();
};

#endif
