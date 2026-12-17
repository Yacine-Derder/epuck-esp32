#include "app_ekf.h"
#include "bridge_transport.h"
#include "bridge_protocol.h"
#include "bridge_config.h"
#include "mul_telemetry.h"
#include "tdoa_replay_wire.h"
#include "ar2_wire.h"
#include "v3_io.h"
#include "v3_gas.h"
#include "stage7_wire.h"
#ifndef BRIDGE_HOST_TEST
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_log.h"
#endif
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdatomic.h>

/* One task exclusively owns BOTH sockets, parsers and queues. The Wi-Fi
 * callback publishes link state and loss; no cross-task socket closes.
 */
static EventGroupHandle_t wifi_group;
static EventBits_t wifi_bit;
static QueueHandle_t uart_events;
static int uart_port, led_gpio, listener=-1, client=-1;
static bridge_parser_t tcp_parser, uart_parser;
static uint8_t command_input[256];
static size_t command_pos, command_size;
static uint32_t uart_progress, uart_tx_bytes, uart_tx_records, uart_tx_waits, uart_tx_partial;
static uint32_t uart_queue_high, max_commands_per_read, command_pauses, tcp_waits;
static uint32_t last_owner_ms, max_owner_gap_ms, last_uart_rx_ms, last_tcp_send_ms;
static unsigned command_records;
static bool owner_seen;
static bridge_queue_t uart_out, tcp_out, telemetry_out, sensor_out;
static uint32_t sensor_drops, log_records, tcp_bytes_sent, uart_bytes_received, tcp_control_full;
static unsigned tcp_uwb_streak;
static void drain_tcp(uint32_t now);
static uint32_t telemetry_at[BRIDGE_SLOTS],telemetry_drops,telemetry_corrupt,telemetry_uart_errors,telemetry_high,last_telemetry_stats;
static unsigned char telemetry_essential[BRIDGE_SLOTS];
static char session[17];
#if BRIDGE_EPUCK_V3
static char stm_session[17];
static bool stm_ready, stm_discard;
static void v3_status(char *out, size_t cap);
static uint32_t next_open, next_hb, stm_seen, tcp_first;
static uint32_t uart_queued[BRIDGE_SLOTS];
#define STM_SESSION stm_session
#else
#define STM_SESSION session
#endif
static uint32_t ekf_generation;
static unsigned ready;
static uint32_t opened_at, last_progress, led_until;
static const char *const BRIDGE_TAG="bridge";
static char stm_diagnostic[280];
/* Keep the loss pending even if IP returns before the transport task polls. */
static atomic_int pending_wifi_loss = -1;
void bridge_transport_wifi_lost(int reason)
{
#if BRIDGE_EPUCK_V3
  v3_io_owner(0);
  v3_gas_stop();
#endif
  atomic_store(&pending_wifi_loss,reason);
}
static int send_flags(void)
{
  int flags=MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
  flags|=MSG_NOSIGNAL;
#endif
  return flags;
}
static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time()/1000); }

static void reset_command_input(void)
{
  command_pos=command_size=0;
  command_records=0;
  memset(&tcp_parser,0,sizeof(tcp_parser));
}

static bool enqueue_uart(const char *line)
{
  bool empty=uart_out.count==0;
#if BRIDGE_EPUCK_V3
  uart_queued[uart_out.head]=now_ms();
#endif
  if(!bridge_push(&uart_out,line))return false;
  if(empty)uart_progress=now_ms();
  if(uart_out.count>uart_queue_high)uart_queue_high=uart_out.count;
  return true;
}

#if BRIDGE_EPUCK_V3
static void stm_reset(uint32_t now)
{
  char closing[64];
  bool partial=uart_out.offset!=0;
  memset(&uart_out,0,sizeof uart_out);
  if(stm_session[0]) {
    snprintf(closing,sizeof closing,"%s\nCLOSE %s",partial?"\t":"",stm_session);
    (void)enqueue_uart(closing);
  }
  stm_session[0]=0;
  stm_ready=false;
  unsigned keep=telemetry_out.offset?1U:0U;
  telemetry_drops+=telemetry_out.count-keep;
  telemetry_out.count=keep;
  telemetry_out.head=(telemetry_out.tail+keep)%BRIDGE_SLOTS;
  stm_diagnostic[0]=0;
  next_open=now;
}

static void stm_service(uint32_t now)
{
  if(stm_ready && now-stm_seen>=1800U) stm_reset(now);
  if(!stm_ready && (int32_t)(now-next_open)>=0 && uart_out.count<BRIDGE_SLOTS) {
    char record[32];
    snprintf(stm_session,sizeof stm_session,"%08" PRIx32 "%08" PRIx32,esp_random(),esp_random());
    snprintf(record,sizeof record,"OPEN %s",stm_session);
    (void)enqueue_uart(record);
    next_open=now+500U;
  }
  if(stm_ready && (int32_t)(now-next_hb)>=0 && uart_out.count<BRIDGE_SLOTS) {
    char record[40];
    snprintf(record,sizeof record,"CMD %s CONTROL_HB",stm_session);
    (void)enqueue_uart(record);
    next_hb=now+250U;
  }
}
#endif

static void disconnect_client(const char *reason, int detail)
{
  if (client<0) return; /* Exactly one diagnostic per active-session teardown. */
  if (!++ekf_generation) ++ekf_generation;
  app_ekf_reset(ekf_generation);
#if BRIDGE_EPUCK_V3
  v3_io_owner(0);
  v3_gas_stop();
#endif
  uint32_t now=now_ms();
  ESP_LOGW(BRIDGE_TAG,
      "disconnect reason=%s session=%s detail=%d uart_q=%u tcp_q=%u age_ms=%" PRIu32 " stall_ms=%" PRIu32 " stm_diag=%s",
      reason,session,detail,uart_out.count,tcp_out.count,
      (uint32_t)(now-opened_at),(uint32_t)(now-last_progress),
      stm_diagnostic[0]?stm_diagnostic:"-");
  /* One nonblocking attempt only. Do not splice a notice into a partially
   * transmitted record, drain queues, wait for ACKs or defer STOP/CLOSE.
   */
  if (tcp_out.offset==0U && telemetry_out.offset==0U && sensor_out.offset==0U) {
    char notice[384];
    int n=snprintf(notice,sizeof(notice),"DISCONNECT %s reason=%s detail=%d stm=%s\n",
                   session,reason,detail,stm_diagnostic[0]?stm_diagnostic:"-");
    if (n>0 && n<(int)sizeof(notice)) (void)send(client,notice,(size_t)n,send_flags());
  }
  close(client); client=-1; ready=0;
  sensor_drops+=sensor_out.count;memset(&sensor_out,0,sizeof(sensor_out));tcp_uwb_streak=0;
  telemetry_drops+=telemetry_out.count;memset(&telemetry_out,0,sizeof(telemetry_out));
  memset(&tcp_out,0,sizeof(tcp_out)); reset_command_input();
  /* Cancel unsent old movement and delimit any UART line partly written.
   * CLOSE precedes any replacement OPEN; stale RSPs are session filtered.
   */
  /* A bare LF would execute a cancelled command if only its LF was left. */
#if BRIDGE_EPUCK_V3
  stm_reset(now);
#else
  char loss[64];
  bool partial_command=uart_out.offset!=0U;
  memset(&uart_out,0,sizeof(uart_out));
  snprintf(loss,sizeof(loss),"%s\nCLOSE %s",partial_command?"\t":"",session);
  (void)enqueue_uart(loss);
#endif
  memset(&uart_parser,0,sizeof(uart_parser));
}
static void listener_error(const char *reason,int code)
{
  static const char *last_reason;
  static int last_code;
  static uint32_t logged_at, suppressed;
  uint32_t now=now_ms();
  if (!last_reason || strcmp(last_reason,reason)!=0 || last_code!=code || (uint32_t)(now-logged_at)>=1000U) {
    ESP_LOGE(BRIDGE_TAG,"listener reason=%s session=- detail=%d port=3333 suppressed=%" PRIu32,reason,code,suppressed);
    last_reason=reason; last_code=code; logged_at=now; suppressed=0U;
  } else ++suppressed;
}
static int create_listener(void)
{
  int fd=socket(AF_INET,SOCK_STREAM,IPPROTO_IP), one=1;
  struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons(3333),.sin_addr.s_addr=htonl(INADDR_ANY)};
  if (fd<0) { listener_error("tcp_socket_error",errno); return -1; }
  setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
  if (bind(fd,(struct sockaddr *)&address,sizeof(address))<0) {
    listener_error("tcp_bind_error",errno); close(fd); return -1;
  }
  if (listen(fd,1)<0) { listener_error("tcp_listen_error",errno); close(fd); return -1; }
  if (fcntl(fd,F_SETFL,O_NONBLOCK)<0) { listener_error("tcp_listener_nonblocking_error",errno); close(fd); return -1; }
  return fd;
}
static void accept_client(uint32_t now)
{
  int fd=accept(listener,NULL,NULL);
  if (fd<0) return;
  if (client>=0) {
    ESP_LOGW(BRIDGE_TAG,"reject reason=controller_busy session=%s socket=%d",session,fd);
    const char *busy="DISCONNECT - reason=controller_busy port=3333; close the existing collector/ROS/client first\n";
    (void)send(fd,busy,strlen(busy),send_flags());
    close(fd); return;
  }
  if (fcntl(fd,F_SETFL,O_NONBLOCK)<0) {
    ESP_LOGW(BRIDGE_TAG,"reject reason=socket_nonblocking_error session=- detail=%d socket=%d",errno,fd);
    close(fd); return;
  }
  client=fd; ready=0; opened_at=last_progress=now;
  if (!++ekf_generation) ++ekf_generation;
  app_ekf_reset(ekf_generation);
  snprintf(session,sizeof(session),"%08" PRIx32 "%08" PRIx32,esp_random(),esp_random());
  sensor_drops+=sensor_out.count;memset(&sensor_out,0,sizeof(sensor_out));tcp_uwb_streak=0;
  telemetry_drops+=telemetry_out.count;memset(&telemetry_out,0,sizeof(telemetry_out));
  memset(&tcp_out,0,sizeof(tcp_out)); reset_command_input();
  stm_diagnostic[0]=0;
  ESP_LOGI(BRIDGE_TAG,"accepted session=%s socket=%d uart_q=%u tcp_q=%u",session,client,uart_out.count,tcp_out.count);
#if BRIDGE_EPUCK_V3
  v3_io_owner(ekf_generation);
  ready=1;
  char record[40];
  snprintf(record,sizeof record,"SESSION %s READY",session);
  (void)bridge_push(&tcp_out,record);
  next_open=now;
#else
  char record[64]; snprintf(record,sizeof(record),"OPEN %s",session);
  if (!enqueue_uart(record)) disconnect_client("uart_tx_queue_full",0);
#endif
}
/* Bounded FIFO with observation admission priority. Never replace a partly
 * transmitted line; keep original sequence order among retained records. */
static void queue_telemetry(const char *line,unsigned essential) {
  bridge_queue_t *q=&telemetry_out;
  if(q->count==BRIDGE_SLOTS) {
    unsigned victim=0;
    if(essential) {
      while(victim<q->count && (telemetry_essential[(q->tail+victim)%BRIDGE_SLOTS] ||
            (victim==0 && q->offset)))victim++;
    }
    if(!essential || victim==q->count){telemetry_drops++;return;}
    for(unsigned i=victim;i+1<q->count;i++) {
      unsigned dst=(q->tail+i)%BRIDGE_SLOTS,src=(q->tail+i+1)%BRIDGE_SLOTS;
      memcpy(q->data[dst],q->data[src],BRIDGE_LINE);q->length[dst]=q->length[src];
      telemetry_at[dst]=telemetry_at[src];telemetry_essential[dst]=telemetry_essential[src];
    }
    q->head=(q->head+BRIDGE_SLOTS-1)%BRIDGE_SLOTS;q->count--;telemetry_drops++;
  }
  telemetry_at[q->head]=now_ms();telemetry_essential[q->head]=(unsigned char)essential;
  if(!bridge_push(q,line))telemetry_drops++;
  if(q->count>telemetry_high)telemetry_high=q->count;
}
static void reply_tcp(const char *line)
{
  if(tcp_out.count==BRIDGE_SLOTS)drain_tcp(now_ms());
  if(client>=0 && !bridge_push(&tcp_out,line)) {
    ++tcp_control_full;
    disconnect_client("tcp_tx_queue_full",0);
  }
}

static bool measurement_ready(void)
{
#if BRIDGE_EPUCK_V3
  return client>=0 && stm_ready;
#else
  return client>=0 && ready;
#endif
}

static void uart_record(const char *line)
{
  char expected[64];
  if (!strncmp(line,"AR2 ",4)) {
    if (!ar2_wire(line)) {++telemetry_corrupt;return;}
    if (!measurement_ready()) {++telemetry_drops;return;}
    queue_telemetry(line,1);
    return;
  }
#if BRIDGE_EPUCK_V3
  int stage7 = stage7_wire(line);
  if (stage7) {
    if (stage7 < 0) ++telemetry_corrupt;
    else if (measurement_ready()) queue_telemetry(line,0);
    else ++telemetry_drops;
    return;
  }
  if (!strncmp(line,"SN2 ",4)) {
    if (strlen(line)!=284 || strspn(line+4,"0123456789ABCDEFabcdef")!=280) {
      ++telemetry_corrupt;
      return;
    }
    if (measurement_ready()) queue_telemetry(line,0);
    else ++telemetry_drops;
    return;
  }
  if (!strncmp(line,"SN1 v=1 ",8) || !strncmp(line,"XR1 v=1 ",8)) {
    if (measurement_ready()) queue_telemetry(line,0);
    else ++telemetry_drops;
    return;
  }
  if (!strncmp(line,"ADC1 ",5) || !strncmp(line,"MR1 ",4) ||
      !strncmp(line,"SL1 ",4) || !strncmp(line,"RANGE ",6)) {
    if (measurement_ready()) queue_telemetry(line,!strncmp(line,"MR1 ",4));
    else ++telemetry_drops;
    return;
  }
#endif
  if(strncmp(line,"UWB1 ",5)==0||strncmp(line,"UWB2 ",5)==0||strncmp(line,"UWB3 ",5)==0) {
    int replay=tdoa_replay_wire(line);
    if(replay){
      if(replay<0){telemetry_corrupt++;return;}
      if(!measurement_ready()){telemetry_drops++;return;}
      queue_telemetry(line,0);return;
    }
    mulTelemetry_t record;
    if(!mulTelemetryDecode(line,&record)){telemetry_corrupt++;return;}
    if(!measurement_ready()){telemetry_drops++;return;}
    queue_telemetry(line,record.type==mulTlmPlanRange||record.type==mulTlmPlanVector||record.type==mulTlmVector||record.type==mulTlmTdoa||record.type==mulTlmRange||record.type==mulTlmObservation);
    return;
  }
  if (client<0) return;
#if BRIDGE_EPUCK_V3
  if (!stm_session[0]) return;
  snprintf(expected,sizeof expected,"SESSION %s READY",stm_session);
  if (!strcmp(line,expected)) {
    stm_ready=true;
    next_hb=stm_seen=now_ms();
    return;
  }
  snprintf(expected,sizeof expected,"SESSION %s LOST",stm_session);
  if (!strcmp(line,expected)) { stm_reset(now_ms()); return; }
  if (!stm_ready) return;
#else
  snprintf(expected,sizeof(expected),"SESSION %s READY",session);
  if (strcmp(line,expected)==0 && !ready) {
    ready=1U;
    ESP_LOGI(BRIDGE_TAG,"handshake_ready session=%s elapsed_ms=%" PRIu32 " uart_q=%u tcp_q=%u",
             session,(uint32_t)(now_ms()-opened_at),uart_out.count,tcp_out.count);
  }
  snprintf(expected,sizeof(expected),"SESSION %s LOST",session);
  if (strcmp(line,expected)==0) { disconnect_client("stm32_session_lost",0); return; }
#endif
  if (strncmp(line,"DIAG ",5U)==0) {
    if (strlen(line)<22U || strncmp(line+5,STM_SESSION,16U)!=0 || line[21]!=' ') return;
#if BRIDGE_EPUCK_V3
    stm_seen=now_ms();
#endif
    snprintf(stm_diagnostic,sizeof(stm_diagnostic),"%.279s",line+22);
  } else if (strncmp(line,"SESSION ",8U)==0) {
    snprintf(expected,sizeof(expected),"SESSION %s READY",session);
    if (strcmp(line,expected)!=0) return;
  } else if (strncmp(line,"RSP ",4U)==0) {
    if (!bridge_reply_matches(line,STM_SESSION)) return;
    line+=21;
  } else if (!strncmp(line,"DATA ",5U) || !strncmp(line,"DATA2 ",6U)) {
    /* Observations cannot consume the reserved command-response queue. */
#if !BRIDGE_EPUCK_V3
    if(!bridge_push(&sensor_out,line))++sensor_drops;
#endif
    return;
  } else if (!strncmp(line,"LOG ",4U)) {
    ++log_records;queue_telemetry(line,0);return;
  } else return;
  /* One UART read can contain more replies than slots even with a fast PC.
   * Drain nonblocking before declaring actual output backpressure. */
  reply_tcp(line);
}
#if BRIDGE_EPUCK_V3
static void v3_status(char *out, size_t cap)
{
  const char *rf=strstr(stm_diagnostic," rf=");
  const char *identity=strstr(stm_diagnostic," node=");
  unsigned node=0, rlr=0;
  if (stm_ready && identity) {
    unsigned parsed_node, parsed_rlr;
    if (sscanf(identity," node=%u rlr=%u",&parsed_node,&parsed_rlr)==2 &&
        parsed_node<255 && parsed_rlr<=1) {
      node=parsed_node;
      rlr=parsed_rlr;
    }
  }
  snprintf(out,cap,"V3STAT esp=ready dspic=%s stm=%s rf=%s node=%u rlr=%u",
    v3_io_ready()?"ready":"unavailable",stm_ready?"ready":"unavailable",
    stm_ready && rf ? (rf[4]=='1'?"on":"off") : "unknown",node,rlr);
}
#endif

static void tcp_record(const char *line)
{
  char record[BRIDGE_LINE];
  if (!ready) {
    if (!bridge_push(&tcp_out,"ERR STM32 session not ready; retry after SESSION READY")) disconnect_client("tcp_tx_queue_full",0);
    return;
  }
  if (!strcmp(line,"EKF") || !strncmp(line,"EKF ",4)) {
    if(!app_ekf_submit(ekf_generation,line,now_ms()))queue_telemetry("EKF ERR worker unavailable/queue full; command not accepted",0);
    return;
  }
#if BRIDGE_EPUCK_V3
  if (v3_gas_command(line,record,sizeof record)) { reply_tcp(record); return; }
  if (!strcmp(line,"HELP")) {
    reply_tcp("M <left> <right> | ARM | STOP | MOTOR_HB | MOTOR_STATUS | STREAM <ms> | STREAM_STATUS | R | V3STAT");
    return;
  }
  if (!strcmp(line,"V3STAT") || !strcmp(line,"LINK_STATUS")) {
    v3_status(record,sizeof record);
    reply_tcp(record);
    return;
  }
  if (!strcmp(line,"CONTROL_HB")) return;
  if (!strcmp(line,"STOP") || !strcmp(line,"ARM") || !strncmp(line,"M ",2) ||
      !strcmp(line,"MOTOR_HB") || !strcmp(line,"MOTOR_STATUS") ||
      !strncmp(line,"STREAM ",7) || !strcmp(line,"STREAM_STATUS") || !strcmp(line,"R")) {
    if(!v3_io_submit(ekf_generation,line,tcp_first)) reply_tcp("ERR dsPIC unavailable or command queue full");
    return;
  }
  if (!stm_ready) { reply_tcp("ERR STM32 session not ready"); return; }
  bool rf_off=!strcmp(line,"off") || !strcmp(line,"rf off") ||
              !strcmp(line,":off") || !strcmp(line,":rf off");
  if (!rf_off && (now_ms()-tcp_first>=200U || uart_out.count>=BRIDGE_SLOTS-1U)) {
    reply_tcp("ERR STM32 command stale or queue full");
    return;
  }
#endif
  int length=snprintf(record,sizeof(record),"CMD %s %s",STM_SESSION,line);
  if (length<0 || (size_t)length>=sizeof record) { reply_tcp("ERR STM32 command length"); return; }
  if (!enqueue_uart(record)) {
#if BRIDGE_EPUCK_V3
    stm_reset(now_ms());
    reply_tcp("ERR STM32 command queue full; session reset");
#else
    disconnect_client("uart_tx_queue_full",0);
#endif
  }
}
/* Each owner pass has a shared UART FIFO write budget. A zero return is
 * backpressure, so stop polling the FIFO until the next pass. */
static void uart_failure(const char *reason,int detail)
{
#if BRIDGE_EPUCK_V3
  ESP_LOGW(BRIDGE_TAG,"STM32 UART reason=%s detail=%d",reason,detail);
  stm_reset(now_ms());
#else
  disconnect_client(reason,detail);
#endif
}

static void drain_uart(unsigned *writes)
{
  while (*writes && uart_out.count) {
    size_t remaining;
    const char *front=bridge_front(&uart_out,&remaining);
    --*writes;
#if BRIDGE_EPUCK_V3
    if (now_ms()-uart_queued[uart_out.tail]>=200U &&
        (uart_out.offset || !strncmp(front,"CMD ",4))) {
      stm_reset(now_ms());
      return;
    }
#endif
    int n=uart_tx_chars(uart_port,front,remaining);
    uint32_t now=now_ms();
    if(n<0) {
      uart_failure("uart_write_error",n);
      *writes=0;
      return;
    }
    if(n==0) {
      ++uart_tx_waits;
      if((uint32_t)(now-uart_progress)>=BRIDGE_UART_STALL_MS)
        uart_failure("uart_output_stalled",0);
      *writes=0;
      return;
    }
    if((size_t)n<remaining){++uart_tx_partial;*writes=0;}
    else ++uart_tx_records;
    uart_tx_bytes+=(uint32_t)n;
    uart_progress=now;
    bridge_advance(&uart_out,(size_t)n);
  }
}

static void read_commands(unsigned *writes)
{
#if BRIDGE_EPUCK_V3
  (void)writes;
#endif
  bool staged=command_pos<command_size;
  uint8_t peek;
  /* Check for peer loss before forwarding queued commands. With staged
   * bytes, leave later bytes in TCP until this read is consumed. */
  int flags=MSG_DONTWAIT | (staged?MSG_PEEK:0);
  int n=recv(client,staged?&peek:command_input,staged?sizeof(peek):sizeof(command_input),flags);
  if(n==0) {
    disconnect_client("tcp_receive_eof",0);
    return;
  }
  if(n<0 && errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR) {
    disconnect_client("tcp_receive_error",errno);
    return;
  }
  if(!staged) {
    if(n<=0)return;
    command_pos=0;
    command_size=(size_t)n;
    command_records=0;
  }
  while(client>=0 && command_pos<command_size) {
    /* Leave unparsed bytes in this read and let TCP hold later data. Never
     * consume a delimiter unless its command can be admitted. */
#if BRIDGE_EPUCK_V3
    if(!tcp_parser.length && !tcp_parser.cr)tcp_first=now_ms();
#else
    if(uart_out.count==BRIDGE_SLOTS) {
      drain_uart(writes);
      if(client<0)return;
      if(uart_out.count==BRIDGE_SLOTS){++command_pauses;return;}
    }
#endif
    size_t limit=tcp_parser.length>=4 && !memcmp(tcp_parser.data,"EKF ",4)?EKF_SERVICE_LINE-2U:63U;
#if BRIDGE_EPUCK_V3
    if(tcp_parser.length>=9 && !memcmp(tcp_parser.data,"loc pose ",9))limit=169U;
#endif
    int parsed=bridge_parse(&tcp_parser,command_input[command_pos++],limit);
    if(parsed<0) {
      disconnect_client(tcp_parser.length>=limit?"tcp_oversized_record":"tcp_malformed_record",(int)tcp_parser.length);
      return;
    }
    if(parsed>0) {
      if(++command_records>max_commands_per_read)max_commands_per_read=command_records;
      tcp_record(tcp_parser.data);
    }
  }
}

/* All classes share a sole writer. A partial line always finishes first.
 * Control wins; a waiting sensor gets a slot after at most three UWB lines. */
static void drain_tcp(uint32_t now)
{
  size_t total=0;
  for(unsigned writes=0;client>=0 && writes<BRIDGE_TCP_BATCH_WRITES && total<BRIDGE_TCP_BATCH_BYTES;writes++) {
    bridge_queue_t *chosen=tcp_out.offset?&tcp_out:telemetry_out.offset?&telemetry_out:sensor_out.offset?&sensor_out:
      tcp_out.count?&tcp_out:(sensor_out.count && (!telemetry_out.count || tcp_uwb_streak>=3U))?&sensor_out:
      telemetry_out.count?&telemetry_out:&sensor_out;
    size_t remaining;const char *front=bridge_front(chosen,&remaining);
    if(!front){last_progress=now;break;}
    if(chosen==&telemetry_out && (uint32_t)(now-telemetry_at[chosen->tail])>=1000U) {
      if(chosen->offset) {disconnect_client("telemetry_partial_stalled",0);break;}
      ++telemetry_drops;
      bridge_advance(chosen,remaining);
      continue;
    }
    if(remaining>BRIDGE_TCP_BATCH_BYTES-total)remaining=BRIDGE_TCP_BATCH_BYTES-total;
    int n=send(client,front,remaining,send_flags());
    if(n>0) {
      unsigned before=chosen->count;bridge_advance(chosen,(size_t)n);total+=(size_t)n;tcp_bytes_sent+=(uint32_t)n;last_progress=last_tcp_send_ms=now;
      if(chosen->count!=before) {
        if(chosen==&sensor_out)tcp_uwb_streak=0;
        else if(chosen==&telemetry_out && tcp_uwb_streak<3U)++tcp_uwb_streak;
      }
    } else {
      if(n==0)disconnect_client("tcp_send_zero",0);
      else if(errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)disconnect_client("tcp_send_error",errno);
      else if(errno!=EINTR) {
        ++tcp_waits;
        if((uint32_t)(now-last_progress)>=500U)disconnect_client("tcp_output_stalled",errno);
      }
      break;
    }
  }
}
static void transport_task(void *argument)
{
  (void)argument;
  for (;;) {
    uint32_t now=now_ms();
    uint32_t gap=now-last_owner_ms;
    if(owner_seen && gap>max_owner_gap_ms)max_owner_gap_ms=gap;
    owner_seen=true;
    last_owner_ms=now;
    unsigned connected=(xEventGroupGetBits(wifi_group)&wifi_bit)!=0;
    int wifi_loss=atomic_exchange(&pending_wifi_loss,-1);
    if (wifi_loss>=0 || !connected) disconnect_client("wifi_lost",wifi_loss>=0?wifi_loss:0);
    if (connected && wifi_loss<0 && listener<0) listener=create_listener();
    if (connected && wifi_loss<0 && listener>=0) accept_client(now);
    uart_event_t event;
    for (unsigned budget=0; budget<BRIDGE_UART_EVENTS && xQueueReceive(uart_events,&event,0); ++budget) {
      if (event.type==UART_FIFO_OVF || event.type==UART_BUFFER_FULL || event.type==UART_FRAME_ERR || event.type==UART_PARITY_ERR) {
        const char *reason=event.type==UART_FIFO_OVF?"uart_fifo_overflow":
                           event.type==UART_BUFFER_FULL?"uart_buffer_overflow":
                           event.type==UART_FRAME_ERR?"uart_framing_error":"uart_parity_error";
        telemetry_uart_errors++;uart_failure(reason,event.type); uart_flush_input(uart_port); memset(&uart_parser,0,sizeof(uart_parser));
#if BRIDGE_EPUCK_V3
        stm_discard=true;
#endif
      }
    }
    uint8_t bytes[256];
    int n=0;unsigned records_since_drain=0;
    /* At100Hz a tick is10ms, not1ms: drain up to2048B per tick, above
     *921600baud's922B/tick. Service TCP between chunks to avoid burst overflow. */
    for(unsigned received=0;received<BRIDGE_RX_BATCH_BYTES;received+=sizeof(bytes)) {
      n=uart_read_bytes(uart_port,bytes,sizeof(bytes),0);
      if(n<0) {uart_failure("uart_read_error",n);break;}
      if(n==0)break;
      uart_bytes_received+=(uint32_t)n;last_uart_rx_ms=now_ms();
      gpio_set_level(led_gpio,1);led_until=now+50U;
      for(int i=0;i<n;i++) {
#if BRIDGE_EPUCK_V3
        if(stm_discard) { if(bytes[i]=='\n')stm_discard=false; continue; }
#endif
        int parsed=bridge_parse(&uart_parser,bytes[i],BRIDGE_LINE-2U);
        if(parsed<0) {
          uart_failure(uart_parser.length>=BRIDGE_LINE-2U?"uart_oversized_record":"uart_malformed_record",(int)uart_parser.length);
          memset(&uart_parser,0,sizeof(uart_parser));
#if BRIDGE_EPUCK_V3
          stm_discard=bytes[i]!='\n';
#endif
        } else if(parsed>0) {
          uart_record(uart_parser.data);
          /* Short LOG/reply records can outnumber slots in a single256B
           * chunk. Give TCP bounded service before that burst fills queues. */
          if(++records_since_drain==4U){drain_tcp(now_ms());records_since_drain=0;}
        }
      }
      drain_tcp(now_ms());
      if(n<(int)sizeof(bytes))break;
    }
    if ((int32_t)(now-led_until)>=0) gpio_set_level(led_gpio,0);
    unsigned uart_writes=BRIDGE_UART_BATCH_WRITES;
    if (client>=0) read_commands(&uart_writes);
#if BRIDGE_EPUCK_V3
    if (client>=0) {
      stm_service(now_ms());
      char motor_line[BRIDGE_LINE];
      for(unsigned budget=0;budget<4 && client>=0 &&
          v3_io_reply(ekf_generation,motor_line,sizeof motor_line);++budget) reply_tcp(motor_line);
      if(client>=0 && sensor_out.count<2 && v3_io_sample(motor_line,sizeof motor_line,now_ms()))
        if(!bridge_push(&sensor_out,motor_line))++sensor_drops;
      if(client>=0 && telemetry_out.count<BRIDGE_SLOTS-2U && v3_gas_sample(motor_line,sizeof motor_line))
        queue_telemetry(motor_line,0);
    }
#endif
    drain_uart(&uart_writes);
    /* Optional results cannot consume the reserved control reply queue. */
#ifdef BRIDGE_HOST_TEST
    app_ekf_worker_step();
#endif
    char ekf_line[EKF_SERVICE_LINE];uint32_t generation;
    for(unsigned budget=0;budget<2 && app_ekf_receive(&generation,ekf_line);budget++)
      if(client>=0 && ready && generation==ekf_generation)queue_telemetry(ekf_line,0);
    now=now_ms();
    if(client>=0&&ready&&(uint32_t)(now-last_telemetry_stats)>=1000U&&tcp_out.count<BRIDGE_SLOTS-4U) {
      char stats[310];last_telemetry_stats=now;
      snprintf(stats,sizeof(stats),"UWBSTAT version=1 dropped=%" PRIu32 " corrupt=%" PRIu32 " uart_errors=%" PRIu32 " depth=%u high=%" PRIu32 " ekf_dropped=%" PRIu32 " sensor_dropped=%" PRIu32 " rx_bytes=%" PRIu32 " tcp_bytes=%" PRIu32 " control_full=%" PRIu32 " baud=%u",
        telemetry_drops,telemetry_corrupt,telemetry_uart_errors,telemetry_out.count,telemetry_high,app_ekf_dropped(),sensor_drops,uart_bytes_received,tcp_bytes_sent,tcp_control_full,BRIDGE_UART_BAUD);
      queue_telemetry(stats,0);
#if BRIDGE_EPUCK_V3
      v3_status(stats,sizeof stats);
      queue_telemetry(stats,0);
#endif
      if(telemetry_out.count<BRIDGE_SLOTS-2U) {
        char link[BRIDGE_LINE];
        snprintf(link,sizeof(link),"BRIDGE v=1 ms=%" PRIu32 " rx_ms=%" PRIu32
          " sent_ms=%" PRIu32 " owner_gap_ms=%" PRIu32 " uq=%u uq_high=%" PRIu32
          " batch=%" PRIu32 " pause=%" PRIu32 " ubytes=%" PRIu32 " urecords=%" PRIu32
          " uzero=%" PRIu32 " upart=%" PRIu32 " twait=%" PRIu32,
          now,last_uart_rx_ms,last_tcp_send_ms,max_owner_gap_ms,uart_out.count,uart_queue_high,
          max_commands_per_read,command_pauses,uart_tx_bytes,uart_tx_records,
          uart_tx_waits,uart_tx_partial,tcp_waits);
        queue_telemetry(link,0);
        max_owner_gap_ms=0;
      }
    }
    drain_tcp(now_ms());
    if (client>=0 && !ready && (uint32_t)(now-opened_at)>=1000U) disconnect_client("session_handshake_timeout",0);
    vTaskDelay(1); /* No delay inside UART RX or socket writes. */
  }
}
void bridge_transport_start(EventGroupHandle_t wifi,EventBits_t connected,int uart,int led,QueueHandle_t events)
{
  wifi_group=wifi; wifi_bit=connected; uart_port=uart; led_gpio=led; uart_events=events;
  configASSERT(xTaskCreate(transport_task,"bridge_transport",6144,NULL,5,NULL)==pdPASS);
}
