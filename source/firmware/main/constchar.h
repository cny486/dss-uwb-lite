#ifndef _CON_CHAR_H_
#define _CON_CHAR_H_

extern const char AT_header[];      // {AT+}
extern const char BD_header[];      // {BD+}

extern const char command_WIFI[];       // {WIFI}
extern const char command_TCP[];        // {TCP}
extern const char command_DATA[];       // {DATA}
extern const char command_FILE[];       // {FILE}
extern const char command_RM[];         // {RM}
extern const char command_GPS[];        // {GPS}
extern const char command_STA[];        // {STA}
extern const char command_STAG[];       // {STAG}
extern const char command_UUID[];       // {UUID}
extern const char command_ADS[];        // {ADS}
extern const char command_SR[];         // {SR}
extern const char command_GAIN[];       // {GAIN}
extern const char command_SLEP[];       // {SLEP}
extern const char command_SLPC[];       // {SLPC}
extern const char command_IRWK[];       // {IRWK}
extern const char command_REC[];        // {REC}
extern const char command_BAT[];        // {BAT}
extern const char command_NTP[];        // {NTP}
extern const char command_REQ[];        // {REQ}
extern const char command_OTA[];
extern const char command_OTAF[];
extern const char command_OTAD[];
extern const char command_OTAE[];
extern const char command_LED[];
extern const char command_CFG[];
extern const char command_LON[];        // {LON}
extern const char command_LAT[];        // {LAT}
extern const char command_TF[];         // {TF}
extern const char command_PPS[];        // {PPS}
extern const char command_TIME[];       // {TIME}
extern const char command_CTRL[];       // {CTRL}
extern const char command_offset[];
extern const char command_err[];
extern const char command_restart[];
extern const char command_RANGING[];
extern const char command_UWB[];        // {UWB}
extern const char command_BROD[];       // {BROD}
extern const char command_CDRF[];       // {CDRF}
extern const char command_TSRC[];       // {TSRC}
extern const char command_TEST[];       // {TEST}

extern const char EAT_ender[];          // {EAT}
extern const char EBD_ender[];          // {EBD}
extern const char EFI_ender[];          // {EFI}
extern const char EOF_ender[];          // {EOF}
extern const char EST_ender[];          // {EST}
extern const char EOU_ender[];          // {EOU}
extern const char EOC_ender[];          // {EOC}
extern const char EOO_ender[];          // {EOO} OTA end
extern const char EOE_ender[];          // {EOE} error end

extern const char FILE_header[];        // {FILE}
extern const char DATA_header[];        // {DATA}
extern const char STA_header[];         // {STA}

extern const char DAT_header[]; // ASCII for 'DAT' - data, start of message
extern const char DAT2_header[]; // ASCII for 'DAT2' - data2 packet header
extern const char TIME_header[]; // ASCII for 'TIM' - time stamp

extern const char EOM_ender[]; // ASCII for 'EOM' - end of message

extern const char ACK_header[]; // ASCII for 'ACK' - acknowledgement, usually the end of message
extern const char ERROR_header[]; // ASCII for 'xERR' - error message

extern const char heartbeat_chk[3]; // ASCII for 'HRT' - heartbeat check
extern const char heartbeak_resp[3]; // ASCII for 'ALE' - heartbeat response

extern const char NTP_header[];
extern const char CFG_header[];
#endif
