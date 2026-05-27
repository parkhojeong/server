/*
   Copyright (c) 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335
   USA */

/**
  @file

  Implementation of parallel worker threads (PWT) management and execution
  logic.

  Contains
        error_to_queue
                push an error message onto our queue to send to the manager
        PWT_error_handler
                intercept error and warnings, queue them to the manager
        parallel_worker_thread_func
                Entry point for our worker threads
        abort_worker
        pwt_management::free_queue
                helper for error conditions
        pwt_management::init_parallel_workers
                Initialise our parallel worker threads
        pwt_init_psi_keys
                initialize PSI keys
        pwt_management::join_parallel_workers
                process information from worker threads until they are finished
*/


#include "sql_parallel_workers.h"
#include "sql_select.h"
#include "debug_sync.h"
#include "transaction.h"

#ifdef HAVE_PSI_INTERFACE
static PSI_thread_key key_thread_pwt;
static PSI_thread_info all_pwt_threads[]=
{
  { &key_thread_pwt, WORKER_NAME, PSI_FLAG_GLOBAL},
};

static PSI_mutex_key key_mutex_pwt_LOCK_manager,
                     key_mutex_pwt_LOCK_thread,
                     key_mutex_pwt_LOCK_worker;
static PSI_mutex_info all_pwt_mutexes[]=
{
  { &key_mutex_pwt_LOCK_manager,     "pwt_management::LOCK_pwt_manager",  0},
  { &key_mutex_pwt_LOCK_thread,      "pwt_management::LOCK_pwt_thread",   0},
  { &key_mutex_pwt_LOCK_worker,      "pwt_worker::LOCK_worker",           0},
};

static PSI_cond_key key_COND_pwt_new_message, key_COND_pwt_worker;
static PSI_cond_info all_pwt_conds[]=
{
  { &key_COND_pwt_new_message, "pwt_management::COND_pwt_new_message", 0},
  { &key_COND_pwt_worker,      "pwt_worker::COND_worker",              0},
};

static PSI_memory_info all_pwt_memory[]=
{
  { &key_memory_pwt_queued_event,  "pwt_queued_event",        0},
  { &key_memory_pwt_error_message, "pwt_error_message",       0},
  { &key_memory_pwt_workers,       "pwt_management::workers", 0},
  { &key_memory_pwt_db,            "pwt_worker::db",          0},
};
#endif /* HAVE_PSI_INTERFACE */


/**
  @brief
    push an error message onto our queue to send to the manager

  @return
    true      an error occurred
    false     error or warning is queued
*/

bool error_to_queue(THD *thd, pwt_queued_event **event, uint error,
                     Sql_condition::enum_warning_level level, const char *msg)
{
  DBUG_EXECUTE_IF("pwt_error_to_queue_oom",
                  { *event= nullptr; return true; });
  *event= (pwt_queued_event*) my_malloc(key_memory_pwt_queued_event,
                                        sizeof(pwt_queued_event),
                                        MYF(0));
  if (!*event)
    return true;
  (*event)->error= (pwt_error_message*) my_malloc(key_memory_pwt_error_message,
                                                  sizeof(pwt_error_message),
                                                  MYF(0));
  if (!(*event)->error)
  {
    my_free(*event);
    *event= nullptr;
    return true;
  }
  (*event)->data= nullptr;
  (*event)->error->level= level;
  if (level == Sql_condition::enum_warning_level::WARN_LEVEL_ERROR)
    (*event)->error->worker_errno= thd->killed_errno();
  else
    (*event)->error->worker_errno= 0;
  (*event)->error->code= error;
  (*event)->error->message= (char *) my_malloc(key_memory_pwt_error_message,
                                               strlen(msg)+1,
                                               MYF(0));
  if (!(*event)->error->message)
  {
    my_free((*event)->error);
    my_free(*event);
    *event= nullptr;
    return true;
  }
  strmake((*event)->error->message, msg, strlen(msg));
  return false;
}


class PWT_error_handler : public Internal_error_handler
{
public:
  bool handle_condition(THD *thd,
                        uint sql_errno,
                        const char* sql_state,
                        Sql_condition::enum_warning_level *level,
                        const char* msg,
                        Sql_condition ** cond_hdl) override
  {
    if (pwt_worker *worker= thd->pwt_worker_info)
    {
      pwt_queued_event *event;
      if (error_to_queue(thd, &event, sql_errno, *level, msg))
      {
        /*
          Couldn't allocate the queued event. The worker THD's diagnostics
          area is discarded when the worker exits, so flag the manager so it
          can surface a single ER_OUTOFMEMORY warning to the user instead of
          letting this condition vanish.
        */
        mysql_mutex_lock(&worker->manager->LOCK_pwt_thread);
        worker->manager->messages_dropped= true;
        mysql_mutex_unlock(&worker->manager->LOCK_pwt_thread);
        mysql_mutex_lock(&worker->manager->LOCK_pwt_manager);
        mysql_cond_signal(&worker->manager->COND_pwt_new_message);
        mysql_mutex_unlock(&worker->manager->LOCK_pwt_manager);
        return true;
      }
      mysql_mutex_lock(&worker->manager->LOCK_pwt_thread);
      worker->manager->parallel_messages.push_back(event);
      mysql_mutex_unlock(&worker->manager->LOCK_pwt_thread);
    }
    return true;                // no further processing in worker thread
  }

};


/*
  Copy one field's value from one row buffer to another, propagating the null
  state. field_conv() copies only the value bytes, so the null bit has to be
  transferred separately -- otherwise a NULL source would leave the
  destination non-null (showing stale data) and a non-null source would not
  clear a null bit left over from a previous row. set_null/set_notnull are
  safe no-ops when the field is declared NOT NULL.
*/
static inline void copy_field_with_null(Field *to, Field *from)
{
  if (from->is_null())
    to->set_null();
  else
  {
    to->set_notnull();
    field_conv(to, from);
  }
}

#define PARALLEL_WORKER_THREAD_DELAY_WORKER

/**
  @brief
    Entry point for our worker threads, arg supplied by manager details what
    needs to be run
*/

static void *parallel_worker_thread_func(void *arg)
{
  pwt_worker *worker= (pwt_worker*) arg;
#ifdef PARALLEL_WORKER_THREAD_DELAY_WORKER
  struct timespec abs_timeout;
  PSI_stage_info old_stage;
#endif

  PWT_error_handler error_handler;
#ifdef PARALLEL_WORKER_THREAD_DELAY_WORKER
  abs_timeout.tv_nsec= 0;
#endif
  /*
    Set current_thd and thread local storage (my_thread_var) for our new THD
    to ensure they have their own local objects/errors/warnings etc
  */
  void *save= thd_attach_thd(worker->thd);
  my_thread_set_name(worker->thd->connection_name.str);
  THD_STAGE_INFO(worker->thd, stage_sending_data);
  worker->thd->push_internal_handler(&error_handler);

  /*
    START: in lieu of work, wait 1 seconds, push out an error or a warning,
    wait another 1 seconds then exit
  */
#ifdef PARALLEL_WORKER_THREAD_DELAY_WORKER
  abs_timeout.tv_sec= time(0)+1;
  mysql_mutex_lock(&worker->LOCK_worker);
  worker->thd->ENTER_COND(&worker->COND_worker, &worker->LOCK_worker,
                          &stage_sending_data, &old_stage);
  mysql_cond_timedwait(&worker->COND_worker, &worker->LOCK_worker,
                       &abs_timeout);
  worker->thd->EXIT_COND(&old_stage);
#endif

  DBUG_EXECUTE_IF("pwt_error_to_queue_oom",
  {
    push_warning(current_thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                 "This is an example warning to show we can push a "
                 "warning from a worker thread to its manager ");
  });
#ifdef ENABLED_DEBUG_SYNC
  /*
    we can't sync on the managers or our THD, spin the whole thing about
    and use the global signal pool, NO_CLEAR_EVENT is needed because we have
    multiple workers and the wrong one will likely consume the signal.
  */
  DBUG_EXECUTE_IF("pwt_worker_pause_before_signal",
    DBUG_ASSERT(!debug_sync_set_action(worker->thd, STRING_WITH_LEN(
      "now SIGNAL pwt_worker_paused WAIT_FOR pwt_worker_continue NO_CLEAR_EVENT"
      ))););
#endif

  mysql_mutex_lock(&worker->thd->LOCK_thd_kill);
  if (worker->thd->killed)
  {
    mysql_mutex_unlock(&worker->thd->LOCK_thd_kill);
    my_error(ER_QUERY_INTERRUPTED, MYF(0));
    goto worker_thread_exit;
  }
  mysql_mutex_unlock(&worker->thd->LOCK_thd_kill);

  {
    /*
      Scan the first non-const join table into this worker's tmp table.
      Each worker scans its own private copy of that table (worker->scan_table,
      opened with in_use == this worker's thd) so the workers scan truly
      concurrently -- no shared-scan lock is needed. The tmp table is built in
      the source table's column format (see create_postjoin_aggr_table), so we
      copy field by field with field_conv rather than assuming identical record
      layouts.

      The worker only reproduces the source scan; it does not apply WHERE/JOIN
      conditions or run the rest of the join. The manager reads these rows back
      and drives the join itself (see join_parallel_workers).

      Partitioning of the scan across workers is not done yet: with N workers
      each scans the whole table, so the manager sees N copies of the row set.
      A correct result therefore needs parallel_worker_threads=1 for now.
    */
    TABLE *src= worker->scan_table;
    TABLE *dst= worker->parallel_scan_job;
    const uint nfields= src->s->fields;

    // read every column of the source row into record[0]
    src->use_all_columns();
    // we write every column of the tmp row
    dst->use_all_columns();

    // for the duration of our write, we own the destination tmp table
    dst->in_use= worker->thd;

    /*
      Our handle bypassed lock_tables(), so take the engine-level read lock
      ourselves; InnoDB needs this to register the table with its trx before
      a scan. Paired with the F_UNLCK below.
    */
    int err= src->file->ha_external_lock(worker->thd, F_RDLCK);
    if (!err)
    {
      src->file->ha_index_or_rnd_end();    // in case a prior scan was open
      err= src->file->ha_rnd_init_with_error(1);
      if (!err)
      {
        src->file->info(HA_STATUS_VARIABLE);
        dst->file->ha_start_bulk_insert(src->file->stats.records);

        while (!(err= src->file->ha_rnd_next(src->record[0])))
        {
          for (uint k= 0; k < nfields; k++)
            copy_field_with_null(dst->field[k], src->field[k]);
          if ((err= dst->file->ha_write_tmp_row(dst->record[0])))
            break;
        }
        if (err == HA_ERR_END_OF_FILE)
          err= 0;

        int end_err= dst->file->ha_end_bulk_insert();
        src->file->ha_rnd_end();
        if (!err)
          err= end_err;
      }
      src->file->ha_external_lock(worker->thd, F_UNLCK);
    }

    /*
      End the worker's read transaction now, while we are still on the worker
      thread. destroy_background_thd() -> THD::cleanup() rolls the transaction
      back and asserts (trans_check) that the statement transaction is already
      empty, so we must close it out here. We commit rather than roll back:
      the per-worker tmp table is non-transactional, and a rollback would
      raise a "some non-transactional changed tables couldn't be rolled back"
      warning that our error handler would forward to the manager. Any commit
      failure is captured by the installed PWT_error_handler.
    */
    trans_commit_stmt(worker->thd);
    trans_commit(worker->thd);

    /*
      tmp table was created in the manager thread, it needs to be
      cleaned up there too for accounting purposes
    */
    dst->in_use= worker->manager->thd;

    if (err)
    {
      dst->file->print_error(err, MYF(0));
      goto worker_thread_exit;
    }
  }
  // signal manager there is something in the queue,
  mysql_mutex_lock(&worker->manager->LOCK_pwt_manager);
  mysql_cond_signal(&worker->manager->COND_pwt_new_message);
  mysql_mutex_unlock(&worker->manager->LOCK_pwt_manager);

#ifdef PARALLEL_WORKER_THREAD_DELAY_WORKER
  abs_timeout.tv_sec= time(0)+1;
  mysql_mutex_lock(&worker->LOCK_worker);
  worker->thd->ENTER_COND(&worker->COND_worker, &worker->LOCK_worker,
                          &stage_sending_data, &old_stage);
  mysql_cond_timedwait(&worker->COND_worker, &worker->LOCK_worker,
                       &abs_timeout);
  worker->thd->EXIT_COND(&old_stage);
#endif

  mysql_mutex_lock(&worker->thd->LOCK_thd_kill);
  if (worker->thd->killed)
  {
    my_error(ER_QUERY_INTERRUPTED, MYF(0));
  }
  mysql_mutex_unlock(&worker->thd->LOCK_thd_kill);

  // END: in lieu of work

worker_thread_exit:

  // manager needs to see this as atomic
  mysql_mutex_lock(&worker->LOCK_worker);
  /*
    LOCK_thd_kill is the canonical guard for thd->killed; a user-issued
    KILL on this worker's thread_id goes through THD::awake() which holds
    LOCK_thd_kill but not LOCK_worker, so we must nest both to get a
    race-free snapshot for the manager.
    Lock order matches join_parallel_workers().
  */
  mysql_mutex_lock(&worker->thd->LOCK_thd_kill);
  worker->killed= worker->thd->killed;       // save this flag, THD is destroyed
  mysql_mutex_unlock(&worker->thd->LOCK_thd_kill);
  worker->thd->pop_internal_handler();       // maybe not needed
  worker->finished= true;
  THD *thd= worker->thd;
  worker->thd= nullptr;
  mysql_mutex_unlock(&worker->LOCK_worker);

  /*
    Close our private source table while we are still attached to our THD
    (current_thd == thd) and, crucially, before destroy_background_thd()
    tears down the THD's transaction: the engine handle's close frees state
    that references that transaction (InnoDB's prebuilt). The manager never
    touches a started worker's scan_table, so no lock is needed here.
  */
  if (worker->scan_table)
  {
    closefrm(worker->scan_table);
    my_free(worker->scan_table);
    worker->scan_table= nullptr;
  }

  // signal manager again to wake up and end this thread
  mysql_mutex_lock(&worker->manager->LOCK_pwt_manager);
  mysql_cond_signal(&worker->manager->COND_pwt_new_message);
  mysql_mutex_unlock(&worker->manager->LOCK_pwt_manager);

  /*
    executing this sets my_thread_var to null, stopping our ability use
    the normal mutex mechanisms, so we operate this outside the locked region
    on a copy of our THD pointer
  */
  thd_detach_thd(save);
  server_threads.erase(thd);
  destroy_background_thd(thd);

  return nullptr;
}

/**
  @brief
    Abort this worker, called as part of an error condition

  The worker may already be tearing itself down: parallel_worker_thread_func
  nulls worker->thd and destroys the THD under LOCK_worker. Take that lock
  and only awake() if the worker hasn't yet entered its exit section; if
  it has, the worker is on its way out and pthread_join will reap it.
*/

void abort_worker(pwt_worker *worker)
{
  mysql_mutex_lock(&worker->LOCK_worker);
  if (worker->thd)
    worker->thd->awake(ABORT_QUERY);
  mysql_mutex_unlock(&worker->LOCK_worker);
  pthread_join(worker->pthread, nullptr);
  mysql_mutex_destroy(&worker->LOCK_worker);
  mysql_cond_destroy(&worker->COND_worker);
}


/**
   @brief
     Free our message queue, discard the messages
*/

void pwt_management::free_queue()
{
  // process queue
  if (!parallel_messages.head())
    return;

  mysql_mutex_lock(&LOCK_pwt_thread);
  pwt_queued_event *event;
  while ((event= parallel_messages.get()))
  {
    if (pwt_error_message *err= event->error)
    {
      my_free(err->message);
      my_free(err);
    }
    if (event->data)
    {
      // TODO: free associated
    }
    my_free(event);
  }
  mysql_mutex_unlock(&LOCK_pwt_thread);
}


/**
  @brief
    Initialise our parallel worker threads, setting their own new THD objects.
    Set up our mutexs for synchronization.
    Register our new threads in server_threads.

    Called from the management thread for applicable queries at the top level.
*/

bool pwt_management::init_parallel_workers(THD *thd, JOIN *join)
{
  bool result= false;
  uint i= 0;

  if (const uint n= thd->variables.parallel_worker_threads)
  {
    this->join= join;
    this->thd= thd;
    JOIN_TAB *tab= join->parallel_scan_join_tab;
    if (!tab)   // nothing to do
    {
      nworkers= 0;
      return false;
    }

    if (n != tab->parallel_tmp_tables.elements())
      return true;

    workers= (pwt_worker *) my_malloc(key_memory_pwt_workers,
                                      n * sizeof(pwt_worker),
                                      MYF(MY_WME | MY_ZEROFILL));
    if (!workers)
      return true;

    nworkers= n;

    mysql_mutex_init(key_mutex_pwt_LOCK_manager, &LOCK_pwt_manager,
                     MY_MUTEX_INIT_SLOW);
    mysql_mutex_init(key_mutex_pwt_LOCK_thread, &LOCK_pwt_thread,
                     MY_MUTEX_INIT_SLOW);
    mysql_cond_init(key_COND_pwt_new_message, &COND_pwt_new_message, NULL);

    for (i= 0; i < n; i++)
    {
      workers[i].thd= create_background_thd();
      if (!workers[i].thd)
      {
        result= true;
        goto cleanup_old_workers;
      }

      workers[i].manager= this;
      mysql_mutex_init(key_mutex_pwt_LOCK_worker, &workers[i].LOCK_worker,
                       MY_MUTEX_INIT_FAST);
      mysql_cond_init(key_COND_pwt_worker, &workers[i].COND_worker, nullptr);
      workers[i].thd->system_thread= SYSTEM_THREAD_GENERIC;
      size_t len= my_snprintf(workers[i].conn_name, MAX_THREAD_NAME,
                              WORKER_NAME);
      workers[i].thd->connection_name.str= workers[i].conn_name;
      workers[i].thd->connection_name.length= len;
      workers[i].thd->security_ctx= thd->security_ctx;
      workers[i].thd->set_command(thd->get_command());
      if (thd->db.str)
      {
        // explicit call in ~THD/THD::free_connection()/my_free, so we do this
        workers[i].thd->db.str= (char*)my_malloc(key_memory_pwt_db,
                                                 thd->db.length+1,
                                                 MYF(0));
        if (!workers[i].thd->db.str)
        {
          result= true;
          goto cleanup_db_string;
        }

        strmake(const_cast<char*>(workers[i].thd->db.str), thd->db.str,
                thd->db.length);
        workers[i].thd->db.length= thd->db.length;
      }
      else
      {
        workers[i].thd->db.str= nullptr;
        workers[i].thd->db.length= 0;
      }
      workers[i].thd->start_utime= thd->start_utime;
      workers[i].thd->thread_id= next_thread_id();
      my_snprintf(workers[i].info, sizeof(workers[i].info),
                  WORKER_NAME " %u " CONNECTION_NAME_THREAD " %llu",
                  i+1, thd->thread_id);
      workers[i].thd->query_string= CSET_STRING(workers[i].info,
                                                strlen(workers[i].info),
                                                workers[i].thd->query_charset());
      workers[i].thd->pwt_worker_info= workers+i;
      workers[i].finished= workers[i].joined= false;
      workers[i].killed= NOT_KILLED;
      workers[i].parallel_scan_job= tab->parallel_tmp_tables.at(i);

      /*
        Give this worker its own TABLE+handler for the manager's first
        non-const source table, opened from the shared TABLE_SHARE.

        open_table_from_share() runs here on the manager thread, so the open
        must happen with in_use == current_thd: handler::ha_thd() asserts
        table->in_use == current_thd, and ha_innobase::open() calls it. So we
        open under the manager's thd, then repoint in_use at the worker.

        That is enough for engines that cache the THD: InnoDB sets m_user_thd
        lazily on the first operation (update_thd()), not at open time, so it
        binds to the worker when the worker scans on its own thread. Each
        worker thus gets a private handler and they scan concurrently without
        a shared-scan lock.
      */
      {
        TABLE *src= (join->join_tab + join->const_tables)->table;
        TABLE *st= (TABLE*) my_malloc(key_memory_TABLE, sizeof(TABLE),
                                      MYF(MY_WME | MY_ZEROFILL));
        if (!st)
        {
          result= true;
          goto cleanup_db_string;
        }
        if (open_table_from_share(thd, src->s, &src->s->table_name,
                                  HA_OPEN_KEYFILE | HA_TRY_READ_ONLY,
                                  EXTRA_RECORD, thd->open_options, st,
                                  false, nullptr))
        {
          my_free(st);
          result= true;
          goto cleanup_db_string;
        }
        st->in_use= workers[i].thd;
        workers[i].scan_table= st;
      }

      server_threads.insert(workers[i].thd);  // +information_schema.processlist

      if (mysql_thread_create(key_thread_pwt, &workers[i].pthread, nullptr,
                              parallel_worker_thread_func, &workers[i]))
      {
        result= true;
        goto cleanup_thread_create;
      }
    }
    this->thd= thd;
    return result;
  }
  else
    return false;

cleanup_thread_create:
  server_threads.erase(workers[i].thd);
  /*
    The worker thread never started, so close the source table we opened for
    it here. Safe from the manager thread: nothing scanned through it, so the
    engine handle holds no transaction state (InnoDB's close just frees the
    prebuilt). Started workers close their own scan_table on exit.
  */
  if (workers[i].scan_table)
  {
    closefrm(workers[i].scan_table);
    my_free(workers[i].scan_table);
    workers[i].scan_table= nullptr;
  }

cleanup_db_string:
  /*
    destroy_background_thd() requires current_thd to be NULL because it
    re-attaches the background THD to this thread's TLS. We are running on
    the user's query thread (current_thd == manager thd), so save/null/
    restore around the call. Mirrors the create_background_thd() pattern.
  */
  {
    THD *save_thd= current_thd;
    set_current_thd(nullptr);
    destroy_background_thd(workers[i].thd);
    set_current_thd(save_thd);
  }
  mysql_mutex_destroy(&workers[i].LOCK_worker);
  mysql_cond_destroy(&workers[i].COND_worker);

cleanup_old_workers:
  for (uint j= 0; j < i; j++)
    abort_worker(workers+j);
  free_queue();
  my_free(workers);
  workers= nullptr;
  nworkers= 0;
  mysql_cond_destroy(&COND_pwt_new_message);
  mysql_mutex_destroy(&LOCK_pwt_manager);
  mysql_mutex_destroy(&LOCK_pwt_thread);

  return result;
}

#ifdef HAVE_PSI_INTERFACE
void pwt_init_psi_keys(void)
{
  const char *category= "sql";
  int count;
  count= array_elements(all_pwt_threads);
  PSI_server->register_thread(category, all_pwt_threads, count);
  count= array_elements(all_pwt_mutexes);
  mysql_mutex_register(category, all_pwt_mutexes, count);
  count= array_elements(all_pwt_conds);
  mysql_cond_register(category, all_pwt_conds, count);
  count= array_elements(all_pwt_memory);
  mysql_memory_register(category, all_pwt_memory, count);
}
#endif


/*
  Pluggable read functions that feed the first join_tab from the merged
  worker tmp table (join->parallel_scan_source) instead of scanning the real
  first table. Each tmp row is copied field-by-field into the real table's
  record[0] so the manager's nested-loop join evaluates exactly as if it had
  scanned the table itself. parallel_scan_read_first opens the scan and reads
  the first row; parallel_scan_read_next reads each subsequent row.
*/
static int parallel_scan_read_next(READ_RECORD *info)
{
  TABLE *dst= info->table;                       // real first table
  TABLE *src= dst->reginfo.join_tab->join->parallel_scan_source;
  int err= src->file->ha_rnd_next(src->record[0]);
  if (err)
  {
    if (err == HA_ERR_END_OF_FILE)
      src->file->ha_rnd_end();
    return report_error(src, err);               // maps EOF -> -1
  }
  for (uint k= 0; k < dst->s->fields; k++)
    copy_field_with_null(dst->field[k], src->field[k]);
  return 0;
}


static int parallel_scan_read_first(JOIN_TAB *tab)
{
  TABLE *src= tab->join->parallel_scan_source;
  src->use_all_columns();
  src->file->ha_index_or_rnd_end();              // in case a scan was open
  if (src->file->ha_rnd_init_with_error(1))
    return -1;
  tab->table->status= 0;
  tab->read_record.table= tab->table;
  tab->read_record.read_record_func= parallel_scan_read_next;
  return parallel_scan_read_next(&tab->read_record);
}


// Append all rows from src into dst. Returns 0 on success, error code otherwise.
static int append_tmp_table(TABLE *dst, TABLE *src)
{
  int err;

  src->file->ha_index_or_rnd_end();                       // in case a scan is open
  if ((err= src->file->ha_rnd_init_with_error(1)))
    return err;

  src->file->info(HA_STATUS_VARIABLE);                    // populate stats.records
  dst->file->ha_start_bulk_insert(src->file->stats.records);

  while (!(err= src->file->ha_rnd_next(dst->record[0])))  // read into dst's buffer
  {
    if ((err= dst->file->ha_write_tmp_row(dst->record[0])))
      break;
  }
  if (err == HA_ERR_END_OF_FILE)
    err= 0;

  int end_err= dst->file->ha_end_bulk_insert();
  src->file->ha_rnd_end();
  return err ? err : end_err;
}

/**
  @brief
    Process data {errors, warnings, data, signals} from the workers.

    Currently this is called in the main thread after JOIN::exec_inner, but
    this will need to be disassembled and integrated into the above (or vice
    versa).
*/

void pwt_management::join_parallel_workers(THD *thd, JOIN *join)
{
  bool all_done= false, workers_killed= false;
  PSI_stage_info old_stage;
  struct timespec wait_max;
  wait_max.tv_nsec= 0;
  int killed_from= -1;
  JOIN_TAB *tab= join->join_tab+join->exec_join_tab_cnt();

  while (!all_done)
  {
    wait_max.tv_sec= time(0)+1;                                    // wait 1s
    mysql_mutex_lock(&LOCK_pwt_manager);
    thd->ENTER_COND(&COND_pwt_new_message, &LOCK_pwt_manager,
                    &stage_reading_data_from_parallel_worker, &old_stage);
    mysql_cond_timedwait(&COND_pwt_new_message, &LOCK_pwt_manager, &wait_max);
    thd->EXIT_COND(&old_stage);

    all_done= true;

    // delete worker threads that are finished
    for (uint i= 0; i < nworkers; i++)
    {
      if (workers[i].joined)                                  // already done
        continue;
      mysql_mutex_lock(&workers[i].LOCK_worker);
      if (workers[i].finished)
      {
        mysql_mutex_unlock(&workers[i].LOCK_worker);
        if (workers[i].killed)
        {
          killed_from= i;
          thd->awake(workers[i].killed);
        }
        pthread_join(workers[i].pthread, nullptr);
        mysql_mutex_destroy(&workers[i].LOCK_worker);
        mysql_cond_destroy(&workers[i].COND_worker);
        workers[i].joined= true;
      }
      else
      {
        mysql_mutex_unlock(&workers[i].LOCK_worker);
        all_done= false;
      }
    }

    if (thd->killed && !workers_killed)
    {
      // inform our workers that they are killed
      for (uint i= 0; i < nworkers; i++)
      {
        if (workers[i].joined)
          continue;
        mysql_mutex_lock(&workers[i].LOCK_worker);
        if (workers[i].finished)
        {
          mysql_mutex_unlock(&workers[i].LOCK_worker);
          continue;
        }

        if ((int)i != killed_from)
        {
          mysql_mutex_lock(&workers[i].thd->LOCK_thd_kill);
          workers[i].thd->killed= thd->killed;
          mysql_mutex_unlock(&workers[i].thd->LOCK_thd_kill);
          mysql_cond_signal(&workers[i].COND_worker);
        }
        mysql_mutex_unlock(&workers[i].LOCK_worker);
      }
      workers_killed= true;
    }
    else
    {
      // process queue
      bool surface_drop;
      mysql_mutex_lock(&LOCK_pwt_thread);
      surface_drop= messages_dropped;
      messages_dropped= false;
      pwt_queued_event *event;
      while ((event= parallel_messages.get()))
      {
        if (pwt_error_message *err= event->error)
        {
          /*
            set_overwrite_status to capture a message in our worker THD
            TODO, look at getting rid of this if we can
          */
          // thd->get_stmt_da()->set_overwrite_status(true);
          if (err->level == Sql_condition::enum_warning_level::WARN_LEVEL_ERROR)
            my_message_sql(err->code, err->message, MYF(0));
          else
            push_warning(thd, err->level, err->code, err->message);

          my_free(err->message);
          my_free(err);
        }
        if (event->data)
        {
          // process data from our worker thread
        }
        my_free(event);
      }
      mysql_mutex_unlock(&LOCK_pwt_thread);

      if (surface_drop)
        push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                            ER_OUTOFMEMORY,
                            "Parallel worker diagnostics were dropped due "
                            "to memory allocation failure");
    }
  }
  if (nworkers)
  {
    /*
      Each worker filled its own tmp table with the first table's rows. Merge
      them all into the first tmp (they share the same source-table format)
      and point the join at it. The manager then reads the first join_tab from
      this merged tmp instead of scanning the real first table, and drives the
      rest of the join itself. (Until the scan is partitioned across workers,
      this holds N copies of the row set; use parallel_worker_threads=1 for a
      correct result.)
    */
    for (uint i= 1; i < nworkers; i++)
      append_tmp_table(tab->parallel_tmp_tables.at(0),
                       tab->parallel_tmp_tables.at(i));
    join->parallel_scan_source= tab->parallel_tmp_tables.at(0);

    JOIN_TAB *first= join->join_tab + join->const_tables;
    first->table->reginfo.join_tab= first;
    first->read_first_record= parallel_scan_read_first;
  }

  if (nworkers)
  {
    mysql_cond_destroy(&COND_pwt_new_message);
    mysql_mutex_destroy(&LOCK_pwt_manager);
    mysql_mutex_destroy(&LOCK_pwt_thread);
    my_free(workers);
    workers= nullptr;
  }
}
