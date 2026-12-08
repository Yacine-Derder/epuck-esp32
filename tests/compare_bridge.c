#define main upstream_tests
#include "test_transport.c"
#undef main

int main(int argc, char **argv)
{
    assert(argc==2);
    bool baseline=argv[1][0]=='1';
    int peer=attach("1411714100000000");
    mock_connected=wifi_bit=1;
    mock_time=last_telemetry_stats=100;
    mock_uart_write=128;
    const char *command="MOTOR_STATUS\n";
    for(unsigned i=0;i<9;i++)assert(send(peer,command,strlen(command),0)==(ssize_t)strlen(command));
    owner_once();
    assert((client<0)==baseline);
    if(baseline)assert_reason("uart_tx_queue_full");
    printf("Nine-command burst: %s\n",client<0?"disconnected":"all commands drained");
    if(!baseline){assert(uart_out.count==0);disconnect_client("test_cleanup",0);}
    close(peer);

    peer=attach("1411714200000000");
    mock_time=100;
    queue_telemetry("LOG expired",0);
    mock_time+=1000;
    queue_telemetry("LOG current",0);
    drain_tcp(mock_time);
    char output[64]={0};
    assert(recv(peer,output,sizeof(output)-1,MSG_DONTWAIT)>0);
    assert(!strcmp(output,baseline?"LOG expired\nLOG current\n":"LOG current\n"));
    printf("Recovery after telemetry TTL: %s\n",baseline?"forwarded expired data":"discarded expired data");
    disconnect_client("test_cleanup",0);close(peer);

    peer=attach("1411714300000000");
    tcp_record("M 511 512");
    size_t remaining;
    const char *line=bridge_front(&uart_out,&remaining);
    assert(line && line[remaining-1]=='\n');
    bridge_advance(&uart_out,remaining-1);
    disconnect_client("test_cleanup",0);
    const char *teardown=bridge_front(&uart_out,&remaining);
    assert(teardown && teardown[0]==(baseline?'\n':'\t'));
    printf("Cancellation with only LF pending: %s\n",
           baseline?"completed the cancelled line":"invalidated the cancelled line");
    close(peer);close(listener);
    return 0;
}
