#ifndef SOURCE_LANE_H
#define SOURCE_LANE_H

typedef int lane_command(const char *root, const char *base);
extern lane_command source_cmd_lane;

#endif
