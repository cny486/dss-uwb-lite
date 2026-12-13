# Instrument a build-local copy; never modify the shared ESP-IDF installation.
idf_component_get_property(station_lwip_lib lwip COMPONENT_LIB)
idf_component_get_property(station_lwip_dir lwip COMPONENT_DIR)
set(station_api_source "${station_lwip_dir}/lwip/src/api/api_msg.c")
file(READ "${station_api_source}" station_api_text)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${station_api_source}")

function(station_diag_replace needle replacement)
    string(FIND "${station_api_text}" "${needle}" match_pos)
    if(match_pos EQUAL -1)
        message(FATAL_ERROR "lwIP send diagnostic source mismatch: ${needle}")
    endif()
    string(REPLACE "${needle}" "${replacement}" updated "${station_api_text}")
    set(station_api_text "${updated}" PARENT_SCOPE)
endfunction()

station_diag_replace("static err_t\nlwip_netconn_do_writemore(struct netconn *conn  WRITE_DELAYED_PARAM)"
[=[
/* Runs only in the existing lwIP TCP core context. Rate limit recurring
 * pressure reports globally; timeout reports are always emitted. */
static void
station_send_diag(struct netconn *conn, const char *reason, size_t requested,
                  int write_err, int force)
{
  static u32_t last_report;
  static int reported;
  u32_t now = sys_now();
  struct tcp_pcb *pcb = conn->pcb.tcp;
  if (!force && reported && (u32_t)(now - last_report) < 1000) {
    return;
  }
  reported = 1;
  last_report = now;
  LWIP_PLATFORM_DIAG(("LWIP_TX_DIAG t=%lu reason=%s pcb=%p local_port=%u remote_port=%u requested=%lu accepted=%lu total=%lu snd_buf=%lu snd_buf_limit=%lu qlen=%u qlimit=%u snd_wnd=%lu cwnd=%lu unacked=%u unsent=%u write_err=%d\n",
    (unsigned long)now, reason, (void *)pcb,
    (unsigned)pcb->local_port, (unsigned)pcb->remote_port,
    (unsigned long)requested,
    (unsigned long)conn->current_msg->msg.w.offset,
    (unsigned long)conn->current_msg->msg.w.len,
    (unsigned long)pcb->snd_buf, (unsigned long)TCP_SND_BUF,
    (unsigned)pcb->snd_queuelen,
    (unsigned)LWIP_MIN(TCP_SND_QUEUELEN, (TCP_SNDQUEUELEN_OVERFLOW + 1)),
    (unsigned long)pcb->snd_wnd, (unsigned long)pcb->cwnd,
    (unsigned)(pcb->unacked != NULL), (unsigned)(pcb->unsent != NULL), write_err));
}

static err_t
lwip_netconn_do_writemore(struct netconn *conn  WRITE_DELAYED_PARAM)
]=])

station_diag_replace("    write_finished = 1;\n    if (conn->current_msg->msg.w.offset == 0) {"
"    station_send_diag(conn, \"send_timeout\", conn->current_msg->msg.w.len - conn->current_msg->msg.w.offset, 0, 1);\n    write_finished = 1;\n    if (conn->current_msg->msg.w.offset == 0) {")

station_diag_replace("      if (available < len) {\n        /* don't try to write more than sendbuf */"
"      if (available < len) {\n        station_send_diag(conn, available == 0 ? \"snd_buf_empty\" : \"snd_buf_short\", len, 0, 0);\n        /* don't try to write more than sendbuf */")

station_diag_replace("      err = tcp_write(conn->pcb.tcp, dataptr, len, apiflags);"
"      err = tcp_write(conn->pcb.tcp, dataptr, len, apiflags);\n      if (err != ERR_OK) {\n        station_send_diag(conn, \"tcp_write_error\", len, err, 0);\n      }")

set(station_api_generated "${CMAKE_BINARY_DIR}/station_lwip_diag/api_msg.c")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/station_lwip_diag")
file(WRITE "${station_api_generated}" "${station_api_text}")
get_target_property(station_lwip_sources ${station_lwip_lib} SOURCES)
set(station_api_replaced FALSE)
foreach(station_src IN LISTS station_lwip_sources)
    if(station_src MATCHES "(^|/)api_msg\\.c$")
        list(REMOVE_ITEM station_lwip_sources "${station_src}")
        set(station_api_replaced TRUE)
    endif()
endforeach()
if(NOT station_api_replaced)
    message(FATAL_ERROR "Cannot locate api_msg.c in lwIP target")
endif()
list(APPEND station_lwip_sources "${station_api_generated}")
set_property(TARGET ${station_lwip_lib} PROPERTY SOURCES "${station_lwip_sources}")
message(STATUS "Station lwIP send diagnostics enabled (build-local api_msg.c)")
