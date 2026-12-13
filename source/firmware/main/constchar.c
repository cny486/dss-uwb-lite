//------------------//
//-----命令常量-----//
//-----------------//
//保证全为4位
const char AT_header[] = {0x41, 0x54, 0x2B, 0x00};      // {AT+}
const char BD_header[] = {0x42, 0x44, 0x2B, 0x00};      // {BD+}
const char CFG_header[] = {0x43, 0x46, 0x47, 0x00};     // {CFG}

const char command_WIFI[] = {0x57, 0x49, 0x46, 0x49};       // {WIFI}
const char command_TCP[]   = {0x54, 0x43, 0x50, 0x00};      // {TCP}
const char command_DATA[]  = {0x44, 0x41, 0x54, 0x41};      // {DATA}
const char command_FILE[]  = {0x46, 0x49, 0x4C, 0x45};      // {FILE}
const char command_RM[]    = {0x52, 0x4D, 0x00, 0x00};      // {RM}
const char command_GPS[]   = {0x47, 0x50, 0x53, 0x00};      // {GPS}
const char command_STA[]   = {0x53, 0x54, 0x41, 0x00};      // {STA}
const char command_STAG[]  = {0x53, 0x54, 0x41, 0x47};      // {STAG}
const char command_UUID[]  = {0x55, 0x55, 0x49, 0x44};      // {UUID}
const char command_ADS[]   = {0x41, 0x44, 0x53, 0x00};      // {ADS}
const char command_SR[]    = {0x53, 0x52, 0x00, 0x00};      // {SR}
const char command_GAIN[]  = {0x47, 0x41, 0x49, 0x4E};      // {GAIN}
const char command_SLEP[]  = {0x53, 0x4C, 0x45, 0x50};      // {SLEP}
const char command_SLPC[]  = {0x53, 0x4C, 0x50, 0x43};      // {SLPC}
const char command_IRWK[]  = {'I', 'R', 'W', 'K'};
const char command_REC[]   = {0x52, 0x45, 0x43, 0x00};      // {REC}
const char command_BAT[]   = {0x42, 0x41, 0x54, 0x00};      // {BAT}
const char command_NTP[]   = {0x4E, 0x54, 0x50, 0x00};      // {NTP}
const char command_REQ[]   = {0x52, 0x45, 0x51, 0x00};      // {REQ}
const char command_OTA[]   = {0x4F, 0x54, 0x41, 0x00};      // {OTA}
const char command_OTAF[]  = {0x4F, 0x54, 0x41, 0x46};      // {OTAF}
const char command_OTAD[]  = {0x4F, 0x54, 0x41, 0x44};      // {OTAD}
const char command_OTAE[]  = {0x4F, 0x54, 0x41, 0x45};      // {OTAE}
const char command_LED[] = {0x4c, 0x45, 0x44, 0x00};        // {LED}
const char command_CFG[]   = {0x43, 0x46, 0x47, 0x00};
const char command_err[]   = {0x45, 0x52, 0x52, 0x00};      // {ERR}
const char command_RANGING[] = {0x52, 0x41, 0x4E, 0x47};      // {RANG}
const char command_UWB[]     = {0x55, 0x57, 0x42, 0x00};    // {UWB}\0，占4字节
const char command_BROD[]    = {0x42, 0x52, 0x4F, 0x44};    // {BROD}
const char command_CDRF[]    = {0x43, 0x44, 0x52, 0x46};    // {CDRF}
const char command_TSRC[]    = {'T', 'S', 'R', 'C'};
const char command_TEST[]    = {0x54, 0x45, 0x53, 0x54};    // {TEST}

const char command_offset[]   =  {0x4F, 0x46, 0x53, 0x54};   // {offset}
const char command_restart[] = {0x52, 0x53, 0x54, 0x00};      // {RST}

const char command_LON[]   = {0x4C, 0x4F, 0x4E, 0x00};      // {LON}
const char command_LAT[]   = {0x4C, 0x41, 0x54, 0x00};      // {LAT}
const char command_TF[]    = {0x54, 0x46, 0x00, 0x00};      // {TF}
const char command_PPS[]   = {0x50, 0x50, 0x53, 0x00};      // {PPS}
const char command_TIME[]  = {0x54, 0x49, 0x4D, 0x45};      // {TIME}
const char command_CTRL[]  = {0x43, 0x54, 0x52, 0x4C};      // {CTRL}

const char EAT_ender[] = {0x45, 0x41, 0x54};            // {EAT}
const char EBD_ender[] = {0x45, 0x42, 0x44};            // {EBD}
const char EFI_ender[] = {0x45, 0x46, 0x49};            // {EFI}
const char EOF_ender[] = {0x45, 0x4F, 0x46};            // {EOF}
const char EST_ender[] = {0x45, 0x53, 0x54};            // {EST}
const char EOU_ender[] = {0x45, 0x4F, 0x55};            // {EOU}
const char EOO_ender[] = {0x45, 0x4F, 0x4F};            // {EOO} OTA end
const char EOE_ender[] = {0x45, 0x4F, 0x45};            // {EOE} error end

const char FILE_header[] = {0x46, 0x49, 0x4C, 0x45};    // {FILE}
const char DATA_header[] = {0x44, 0x41, 0x54, 0x41};    // {DATA}
const char STA_header[] = {0x53, 0x54, 0x41, 0x00};     // {STA}

const char DAT_header[] = {0x44, 0x41, 0x54}; // ASCII for 'DAT' - data, start of message
const char DAT2_header[] = {0x44, 0x41, 0x54, 0x32}; // ASCII for 'DAT2' - data2 packet header
const char TIME_header[] = {0x54, 0x49, 0x4D}; // ASCII for 'TIM' - time stamp

extern const char EOF_ender[]; // ASCII for 'EOF' - end of file
const char EOM_ender[] = {0x45, 0x4F, 0x4D}; // ASCII for 'EOM' - end of message
const char EOC_ender[] = {0x45, 0x4F, 0x43}; // ASCII for 'EOC' - end of cfg message

const char ACK_header[] = {0x41, 0x43, 0x4B}; // ASCII for 'ACK' - acknowledgement, usuually the end of message
const char ERROR_header[] = {0x78,0x45, 0x52, 0x52}; // ASCII for 'xERR' - error message

const char heartbeat_chk[3] = {0x48, 0x52, 0x54}; // ASCII for 'HRT' - heartbeat check
const char heartbeak_resp[3] = {0x41, 0x4C, 0x45}; // ASCII for 'ALE' - heartbeat response

const char NTP_header[] = {0xAA, 0x55};
