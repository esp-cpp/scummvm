/* the detection of the engines linked in (startrek, mohawk, scumm) */
#if defined(ENABLE_STARTREK) || defined(DETECTION_FULL)
LINK_PLUGIN(STARTREK_DETECTION)
#endif
#if defined(ENABLE_MOHAWK) || defined(DETECTION_FULL)
LINK_PLUGIN(MOHAWK_DETECTION)
#endif
#if defined(ENABLE_SCUMM) || defined(DETECTION_FULL)
LINK_PLUGIN(SCUMM_DETECTION)
#endif
