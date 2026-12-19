#define VIM_REPEAT_LIMIT 10000u
#define VIM_COMMAND_STORAGE_LIMIT 16777216u
#define VIM_PLUGIN_STATE_MAGIC 0x56494d33u

typedef enum VimMode {
  VIM_MODE_Command,
  VIM_MODE_Insert,
  VIM_MODE_Replace,
  VIM_MODE_Visual,
} VimMode;

typedef enum VimPendingKind {
  VIM_PENDING_None,
  VIM_PENDING_Operator,
  VIM_PENDING_OperatorG,
  VIM_PENDING_Find,
  VIM_PENDING_OperatorFind,
  VIM_PENDING_ReplaceCharacter,
  VIM_PENDING_G,
  VIM_PENDING_Z,
  VIM_PENDING_z,
  VIM_PENDING_InnerWord,
} VimPendingKind;

typedef enum VimOperatorKind {
  VIM_OPERATOR_None,
  VIM_OPERATOR_Delete,
  VIM_OPERATOR_Yank,
  VIM_OPERATOR_Change,
} VimOperatorKind;

typedef enum VimFindKind {
  VIM_FIND_Character,
  VIM_FIND_Till,
} VimFindKind;

typedef enum VimFindDirection {
  VIM_FIND_Forward,
  VIM_FIND_Backward,
} VimFindDirection;

typedef struct VimPluginState {
  uint32_t magic;
  VimMode mode;

  VimPendingKind pending;
  VimOperatorKind operator_kind;
  VimFindKind find_kind;
  VimFindDirection find_direction;

  uint32_t count;
  uint32_t count_active;
  uint32_t count_warning_emitted;

  uint32_t visual_linewise;
  uint32_t visual_anchor_valid;
  uint32_t visual_from_editor_selection;
  uint64_t visual_anchor_offset;

  uint32_t insert_session_start_valid;
  uint64_t insert_session_start_offset;

  Arena* storage;
  uint64_t command_storage_used;
  uint32_t command_storage_warning_emitted;

  Vec4f default_color;
  Vec4f insert_color;
  Vec4f replace_color;
  Vec4f visual_color;
  Vec4f command_cursor_color;
  Vec4f insert_cursor_color;
} VimPluginState;

typedef struct VimQueuedCommand {
  struct VimQueuedCommand* next;
  EditorCmd command;
} VimQueuedCommand;

typedef struct VimCommandQueue {
  VimQueuedCommand* first;
  VimQueuedCommand* last;
  uint64_t count;
} VimCommandQueue;

typedef struct VimFindTarget {
  uint32_t found;
  uint64_t raw_offset;
  uint64_t target_offset;
} VimFindTarget;

static void* vim_arena_array(Arena* arena, uint64_t element_size,
                             uint64_t count, uint64_t align, uint32_t zero) {
  uint64_t max_value = (uint64_t)-1;
  if (arena == 0 || count == 0) {
    return 0;
  }
  if (element_size != 0 && element_size > max_value / count) {
    return 0;
  }
  return arena_push(arena, element_size * count, align, zero);
}

static uint32_t vim_string_is_valid(String8 string) {
  return string.size == 0 || string.str != 0;
}

static void* vim_storage_push(VimPluginState* vim, uint64_t size,
                              uint64_t align, uint32_t zero) {
  uint64_t max_value = (uint64_t)-1;
  uint64_t reservation = size;
  uint64_t alignment_slack = align > 0 ? align - 1 : 0;
  if (reservation > max_value - alignment_slack) {
    return 0;
  }
  reservation += alignment_slack;
  if (vim->storage == 0 ||
      vim->command_storage_used > VIM_COMMAND_STORAGE_LIMIT ||
      reservation > (uint64_t)VIM_COMMAND_STORAGE_LIMIT -
                    vim->command_storage_used) {
    if (!vim->command_storage_warning_emitted) {
      feed_queue_warning(str8_lit("Vim command storage limit reached"));
      vim->command_storage_warning_emitted = 1;
    }
    return 0;
  }

  void* result = arena_push(vim->storage, size, align, zero);
  if (result == 0) {
    if (!vim->command_storage_warning_emitted) {
      feed_queue_warning(str8_lit("Vim command allocation failed"));
      vim->command_storage_warning_emitted = 1;
    }
    return 0;
  }
  vim->command_storage_used += reservation;
  return result;
}

static void* vim_storage_array(VimPluginState* vim, uint64_t element_size,
                               uint64_t count, uint64_t align,
                               uint32_t zero) {
  uint64_t max_value = (uint64_t)-1;
  if (count == 0 ||
      (element_size != 0 && element_size > max_value / count)) {
    return 0;
  }
  return vim_storage_push(vim, element_size * count, align, zero);
}

static String8 vim_copy_string(VimPluginState* vim, String8 source) {
  String8 result = {0};
  if (source.size == 0) {
    return result;
  }
  if (source.str == 0) {
    return result;
  }
  result.str = (char*)vim_storage_push(vim, source.size, 1, 0);
  if (result.str == 0) {
    return result;
  }
  result.size = source.size;
  memcpy(result.str, source.str, source.size);
  return result;
}

static String8 vim_pending_label(VimPluginState* vim) {
  switch (vim->pending) {
    case VIM_PENDING_Operator:
      return str8_lit(" (OP)");
    case VIM_PENDING_OperatorG:
      return str8_lit(" (OP+G)");
    case VIM_PENDING_Find:
      return str8_lit(" (FIND)");
    case VIM_PENDING_OperatorFind:
      return str8_lit(" (OP+FIND)");
    case VIM_PENDING_ReplaceCharacter:
      return str8_lit(" (REPLACE CHAR)");
    case VIM_PENDING_G:
      return str8_lit(" (G)");
    case VIM_PENDING_Z:
      return str8_lit(" (Z)");
    case VIM_PENDING_z:
      return str8_lit(" (z)");
    case VIM_PENDING_InnerWord:
      return str8_lit(" (INNER WORD)");
    case VIM_PENDING_None:
      break;
  }
  return (String8){0};
}

static uint32_t vim_is_insert_like(VimPluginState* vim) {
  return vim->mode == VIM_MODE_Insert || vim->mode == VIM_MODE_Replace;
}

static void vim_clear_pending(VimPluginState* vim) {
  vim->pending = VIM_PENDING_None;
  vim->operator_kind = VIM_OPERATOR_None;
  vim->find_kind = VIM_FIND_Character;
  vim->find_direction = VIM_FIND_Forward;
}

static void vim_clear_count(VimPluginState* vim) {
  vim->count = 0;
  vim->count_active = 0;
  vim->count_warning_emitted = 0;
}

static void vim_clear_visual_state(VimPluginState* vim) {
  vim->visual_linewise = 0;
  vim->visual_anchor_valid = 0;
  vim->visual_from_editor_selection = 0;
  vim->visual_anchor_offset = 0;
}

static void vim_set_mode(VimPluginState* vim, VimMode mode) {
  if (mode != VIM_MODE_Visual) {
    vim_clear_visual_state(vim);
  }
  vim->mode = mode;
}

static uint32_t vim_count_or_one(VimPluginState* vim) {
  return vim->count_active ? vim->count : 1;
}

static uint32_t vim_take_count(VimPluginState* vim) {
  uint32_t result = vim_count_or_one(vim);
  vim_clear_count(vim);
  return result;
}

static void vim_append_count(VimPluginState* vim, uint32_t digit) {
  uint32_t old_count = vim->count;
  uint32_t next_count = old_count;
  uint32_t overflow = 0;

  if (!vim->count_active) {
    next_count = digit;
    vim->count_active = 1;
  } else if (old_count > (VIM_REPEAT_LIMIT - digit) / 10u) {
    next_count = VIM_REPEAT_LIMIT;
    overflow = 1;
  } else {
    next_count = old_count * 10u + digit;
    if (next_count > VIM_REPEAT_LIMIT) {
      next_count = VIM_REPEAT_LIMIT;
      overflow = 1;
    }
  }

  vim->count = next_count;
  if (overflow && !vim->count_warning_emitted) {
    feed_queue_warning(str8_lit("Vim repeat count capped at 10000"));
    vim->count_warning_emitted = 1;
  }
}

static uint32_t vim_is_count_digit(VimPluginState* vim, char character) {
  if (character >= '1' && character <= '9') {
    return 1;
  }
  return character == '0' && vim->count_active;
}

static void vim_warn_multiple_cursor(String8 operation) {
  feed_queue_warning(operation);
}

static uint32_t vim_copy_offsets(VimPluginState* vim, EditorOffsetArray source,
                                 EditorOffsetArray* destination) {
  *destination = (EditorOffsetArray){0};
  if (source.size == 0) {
    return 1;
  }
  if (source.array == 0) {
    return 0;
  }
  destination->array = (uint64_t*)vim_storage_array(
      vim, sizeof(uint64_t), source.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (destination->array == 0) {
    return 0;
  }
  destination->size = source.size;
  memcpy(destination->array, source.array, source.size * sizeof(uint64_t));
  return 1;
}

static uint32_t vim_copy_buffers(VimPluginState* vim, String8Array source,
                                 String8Array* destination) {
  *destination = (String8Array){0};
  if (source.size == 0) {
    return 1;
  }
  if (source.strs == 0) {
    return 0;
  }
  destination->strs = (String8*)vim_storage_array(
      vim, sizeof(String8), source.size,
      FRED_Max(8, FRED_AlignOf(String8)), 1);
  if (destination->strs == 0) {
    return 0;
  }
  destination->size = source.size;
  for (uint64_t index = 0; index < source.size; index += 1) {
    if (!vim_string_is_valid(source.strs[index])) {
      return 0;
    }
    destination->strs[index] = vim_copy_string(vim, source.strs[index]);
    if (source.strs[index].size != 0 && destination->strs[index].str == 0) {
      return 0;
    }
  }
  return 1;
}

static uint32_t vim_queue_command(VimPluginState* vim, VimCommandQueue* queue,
                                  EditorCommands command, uint32_t flags,
                                  String8 buffer, String8Array buffers,
                                  EditorOffsetArray offsets) {
  if (vim->storage == 0 || !vim_string_is_valid(buffer)) {
    return 0;
  }
  if (queue->count == (uint64_t)-1) {
    return 0;
  }

  VimQueuedCommand* entry = (VimQueuedCommand*)vim_storage_push(
      vim, sizeof(VimQueuedCommand), FRED_Max(8, FRED_AlignOf(VimQueuedCommand)), 1);
  if (entry == 0) {
    return 0;
  }

  entry->next = 0;
  entry->command = (EditorCmd){0};
  entry->command.cmd = (uint32_t)command;
  entry->command.flags = flags;
  entry->command.buf = vim_copy_string(vim, buffer);
  if (buffer.size != 0 && entry->command.buf.str == 0) {
    return 0;
  }
  if (!vim_copy_buffers(vim, buffers, &entry->command.buffers)) {
    return 0;
  }
  if (!vim_copy_offsets(vim, offsets, &entry->command.byte_offsets)) {
    return 0;
  }

  if (queue->first == 0) {
    queue->first = entry;
    queue->last = entry;
  } else {
    queue->last->next = entry;
    queue->last = entry;
  }
  queue->count += 1;
  return 1;
}

static uint32_t vim_queue_simple(VimPluginState* vim, VimCommandQueue* queue,
                                 EditorCommands command, uint32_t flags) {
  return vim_queue_command(vim, queue, command, flags,
                           (String8){0}, (String8Array){0},
                           (EditorOffsetArray){0});
}

static uint32_t vim_queue_move(VimPluginState* vim, VimCommandQueue* queue,
                               uint64_t* offsets, uint64_t count,
                               uint32_t flags) {
  EditorOffsetArray source = {0};
  source.array = offsets;
  source.size = count;
  return vim_queue_command(vim, queue, ED_NavMoveCursorTo, flags,
                           (String8){0}, (String8Array){0}, source);
}

static uint32_t vim_queue_repeated_simple(VimPluginState* vim,
                                           VimCommandQueue* queue,
                                           EditorCommands command,
                                           uint32_t flags,
                                           uint32_t repeat) {
  if (repeat == 0) {
    repeat = 1;
  }
  for (uint32_t index = 0; index < repeat; index += 1) {
    if (!vim_queue_simple(vim, queue, command, flags)) {
      return 0;
    }
  }
  return 1;
}

static void vim_flush_commands(EditorCtx* ctx, VimCommandQueue* queue,
                               uint32_t repeat) {
  if (queue->count == 0) {
    return;
  }
  if (repeat == 0) {
    repeat = 1;
  }
  if (repeat > VIM_REPEAT_LIMIT) {
    repeat = VIM_REPEAT_LIMIT;
  }

  for (uint32_t pass = 0; pass < repeat; pass += 1) {
    for (VimQueuedCommand* node = queue->first; node != 0; node = node->next) {
      ed_push_command(ctx, &node->command);
    }
  }
}

static uint32_t vim_get_cursors(Arena* arena, EditorCtx* ctx,
                                EditorCursorArray* result) {
  *result = (EditorCursorArray){0};
  ed_cursor_ranges(arena, ctx, result);
  return result->size != 0;
}

static uint32_t vim_get_single_cursor(Arena* arena, EditorCtx* ctx,
                                      uint64_t* offset) {
  EditorCursorArray cursors = {0};
  ed_cursor_ranges(arena, ctx, &cursors);
  if (cursors.size != 1) {
    return 0;
  }
  uint64_t content_size = ed_content_byte_count(ctx);
  if (cursors.array[0].cursor_off > content_size) {
    return 0;
  }
  *offset = cursors.array[0].cursor_off;
  return 1;
}

static uint32_t vim_get_line_range(EditorCtx* ctx, uint64_t line,
                                   EditorOffsetRange* range) {
  uint64_t line_count = ed_line_count(ctx);
  uint64_t content_size = ed_content_byte_count(ctx);
  if (line == 0 || line > line_count) {
    return 0;
  }
  *range = (EditorOffsetRange){0};
  ed_byte_range_at_line(ctx, line, range);
  if (range->first_off > range->last_off || range->last_off > content_size) {
    return 0;
  }
  return 1;
}

static uint32_t vim_get_current_line(EditorCtx* ctx, uint64_t offset,
                                     uint64_t* line) {
  uint64_t content_size = ed_content_byte_count(ctx);
  if (offset > content_size || ed_line_count(ctx) == 0) {
    return 0;
  }
  *line = ed_line_at_offset(ctx, offset);
  return *line != 0 && *line <= ed_line_count(ctx);
}

static uint64_t* vim_copy_cursor_offsets(Arena* arena,
                                         EditorCursorArray* cursors) {
  uint64_t* offsets = (uint64_t*)vim_arena_array(
      arena, sizeof(uint64_t), cursors->size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (offsets == 0) {
    return 0;
  }
  for (uint64_t index = 0; index < cursors->size; index += 1) {
    offsets[index] = cursors->array[index].cursor_off;
  }
  return offsets;
}

static uint32_t vim_is_space_byte(char value) {
  unsigned char byte = (unsigned char)value;
  return byte == ' ' || byte == '\t' || byte == '\r' ||
         byte == '\n' || byte == '\v' || byte == '\f';
}

static uint32_t vim_is_keyword_byte(char value) {
  unsigned char byte = (unsigned char)value;
  return (byte >= 'a' && byte <= 'z') ||
         (byte >= 'A' && byte <= 'Z') ||
         (byte >= '0' && byte <= '9') ||
         byte == '_' || byte >= 0x80;
}

static uint64_t vim_word_unit_end(String8 text, uint64_t index,
                                  uint64_t size) {
  if (index >= size) {
    return size;
  }
  uint32_t keyword = vim_is_keyword_byte(text.str[index]);
  uint64_t result = index + 1;
  while (result < size) {
    char value = text.str[result];
    if (vim_is_space_byte(value) ||
        vim_is_keyword_byte(value) != keyword) {
      break;
    }
    result += 1;
  }
  return result;
}

static uint32_t vim_word_right_once(Arena* arena, EditorCtx* ctx,
                                    uint64_t cursor_offset,
                                    uint64_t* target_offset) {
  uint64_t line = 0;
  uint64_t line_count = ed_line_count(ctx);
  if (!vim_get_current_line(ctx, cursor_offset, &line) ||
      line_count == 0) {
    return 0;
  }

  for (uint64_t candidate_line = line;;) {
    EditorOffsetRange range = {0};
    String8 text = {0};
    if (vim_get_line_range(ctx, candidate_line, &range)) {
      ed_string_at_range(arena, ctx, &range, &text);
      uint64_t size = range.last_off - range.first_off;
      if (text.size < size) {
        size = text.size;
      }
      if (text.str == 0) {
        size = 0;
      }

      uint64_t index = 0;
      if (candidate_line == line) {
        if (cursor_offset <= range.first_off) {
          index = 0;
        } else if (cursor_offset >= range.last_off) {
          index = size;
        } else {
          index = cursor_offset - range.first_off;
        }
        if (index < size && !vim_is_space_byte(text.str[index])) {
          index = vim_word_unit_end(text, index, size);
        }
      }

      while (index < size && vim_is_space_byte(text.str[index])) {
        index += 1;
      }
      if (index < size) {
        *target_offset = range.first_off + index;
        return 1;
      }
    }

    if (candidate_line >= line_count) {
      break;
    }
    candidate_line += 1;
  }
  return 0;
}

static uint32_t vim_word_right_target(Arena* arena, EditorCtx* ctx,
                                      uint64_t cursor_offset,
                                      uint32_t repeat,
                                      uint64_t* target_offset) {
  if (repeat == 0) {
    repeat = 1;
  }
  uint64_t current = cursor_offset;
  for (uint32_t step = 0; step < repeat; step += 1) {
    uint64_t next = current;
    if (!vim_word_right_once(arena, ctx, current, &next)) {
      break;
    }
    if (next == current) {
      break;
    }
    current = next;
  }
  *target_offset = current;
  return 1;
}

static uint32_t vim_queue_word_right(EditorCtx* ctx, VimPluginState* vim,
                                     VimCommandQueue* queue, uint32_t repeat,
                                     uint32_t flags) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim word motion has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    if (!vim_word_right_target(scratch.arena, ctx,
                               cursors.array[index].cursor_off, repeat,
                               &targets[index])) {
      targets[index] = cursors.array[index].cursor_off;
    }
  }
  uint32_t result = vim_queue_move(vim, queue, targets, cursors.size, flags);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_word_end_once(Arena* arena, EditorCtx* ctx,
                                  uint64_t cursor_offset,
                                  uint64_t* target_offset) {
  uint64_t line = 0;
  uint64_t line_count = ed_line_count(ctx);
  if (!vim_get_current_line(ctx, cursor_offset, &line) ||
      line_count == 0) {
    return 0;
  }

  for (uint64_t candidate_line = line;;) {
    EditorOffsetRange range = {0};
    String8 text = {0};
    if (vim_get_line_range(ctx, candidate_line, &range)) {
      ed_string_at_range(arena, ctx, &range, &text);
      uint64_t size = range.last_off - range.first_off;
      if (text.size < size) {
        size = text.size;
      }
      if (text.str == 0) {
        size = 0;
      }

      uint64_t index = 0;
      uint32_t is_current_line = candidate_line == line;
      if (is_current_line) {
        if (cursor_offset <= range.first_off) {
          index = 0;
        } else if (cursor_offset >= range.last_off) {
          index = size;
        } else {
          index = cursor_offset - range.first_off;
        }

        if (index < size && !vim_is_space_byte(text.str[index])) {
          uint64_t end = vim_word_unit_end(text, index, size);
          if (end > index + 1) {
            *target_offset = range.first_off + end - 1;
            return 1;
          }
          index = end;
        }
      }

      while (index < size && vim_is_space_byte(text.str[index])) {
        index += 1;
      }
      if (index < size) {
        uint64_t end = vim_word_unit_end(text, index, size);
        *target_offset = range.first_off + end - 1;
        return 1;
      }
    }

    if (candidate_line >= line_count) {
      break;
    }
    candidate_line += 1;
  }
  return 0;
}

static uint32_t vim_word_end_target(Arena* arena, EditorCtx* ctx,
                                    uint64_t cursor_offset, uint32_t repeat,
                                    uint64_t* target_offset) {
  if (repeat == 0) {
    repeat = 1;
  }
  uint64_t current = cursor_offset;
  for (uint32_t step = 0; step < repeat; step += 1) {
    uint64_t next = current;
    if (!vim_word_end_once(arena, ctx, current, &next)) {
      break;
    }
    if (next == current) {
      break;
    }
    current = next;
  }
  *target_offset = current;
  return 1;
}

static uint32_t vim_queue_word_end(EditorCtx* ctx, VimPluginState* vim,
                                   VimCommandQueue* queue, uint32_t repeat,
                                   uint32_t flags) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim word motion has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    if (!vim_word_end_target(scratch.arena, ctx,
                             cursors.array[index].cursor_off, repeat,
                             &targets[index])) {
      targets[index] = cursors.array[index].cursor_off;
    }
  }
  uint32_t result = vim_queue_move(vim, queue, targets, cursors.size, flags);
  scratch_end(scratch);
  return result;
}

static uint64_t vim_chunk_unit_end(String8 text, uint64_t index,
                                   uint64_t size) {
  uint64_t result = index;
  while (result < size && !vim_is_space_byte(text.str[result])) {
    result += 1;
  }
  return result;
}

static uint32_t vim_chunk_right_once(Arena* arena, EditorCtx* ctx,
                                     uint64_t cursor_offset,
                                     uint64_t* target_offset) {
  uint64_t line = 0;
  uint64_t line_count = ed_line_count(ctx);
  if (!vim_get_current_line(ctx, cursor_offset, &line) ||
      line_count == 0) {
    return 0;
  }

  for (uint64_t candidate_line = line;;) {
    EditorOffsetRange range = {0};
    String8 text = {0};
    if (vim_get_line_range(ctx, candidate_line, &range)) {
      ed_string_at_range(arena, ctx, &range, &text);
      uint64_t size = range.last_off - range.first_off;
      if (text.size < size) {
        size = text.size;
      }
      if (text.str == 0) {
        size = 0;
      }

      uint64_t index = 0;
      if (candidate_line == line) {
        if (cursor_offset <= range.first_off) {
          index = 0;
        } else if (cursor_offset >= range.last_off) {
          index = size;
        } else {
          index = cursor_offset - range.first_off;
        }
        if (index < size && !vim_is_space_byte(text.str[index])) {
          index = vim_chunk_unit_end(text, index, size);
        }
      }

      while (index < size && vim_is_space_byte(text.str[index])) {
        index += 1;
      }
      if (index < size) {
        *target_offset = range.first_off + index;
        return 1;
      }
    }

    if (candidate_line >= line_count) {
      break;
    }
    candidate_line += 1;
  }
  return 0;
}

static uint32_t vim_chunk_right_target(Arena* arena, EditorCtx* ctx,
                                       uint64_t cursor_offset,
                                       uint32_t repeat,
                                       uint64_t* target_offset) {
  if (repeat == 0) {
    repeat = 1;
  }
  uint64_t current = cursor_offset;
  for (uint32_t step = 0; step < repeat; step += 1) {
    uint64_t next = current;
    if (!vim_chunk_right_once(arena, ctx, current, &next)) {
      break;
    }
    if (next == current) {
      break;
    }
    current = next;
  }
  *target_offset = current;
  return 1;
}

static uint32_t vim_queue_chunk_right(EditorCtx* ctx, VimPluginState* vim,
                                      VimCommandQueue* queue, uint32_t repeat,
                                      uint32_t flags) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim chunk motion has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_chunk_right_target(scratch.arena, ctx,
                           cursors.array[index].cursor_off, repeat,
                           &targets[index]);
  }
  uint32_t result = vim_queue_move(vim, queue, targets, cursors.size, flags);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_chunk_end_once(Arena* arena, EditorCtx* ctx,
                                   uint64_t cursor_offset,
                                   uint64_t* target_offset) {
  uint64_t line = 0;
  uint64_t line_count = ed_line_count(ctx);
  if (!vim_get_current_line(ctx, cursor_offset, &line) ||
      line_count == 0) {
    return 0;
  }

  for (uint64_t candidate_line = line;;) {
    EditorOffsetRange range = {0};
    String8 text = {0};
    if (vim_get_line_range(ctx, candidate_line, &range)) {
      ed_string_at_range(arena, ctx, &range, &text);
      uint64_t size = range.last_off - range.first_off;
      if (text.size < size) {
        size = text.size;
      }
      if (text.str == 0) {
        size = 0;
      }

      uint64_t index = 0;
      uint32_t is_current_line = candidate_line == line;
      if (is_current_line) {
        if (cursor_offset <= range.first_off) {
          index = 0;
        } else if (cursor_offset >= range.last_off) {
          index = size;
        } else {
          index = cursor_offset - range.first_off;
        }

        if (index < size && !vim_is_space_byte(text.str[index])) {
          uint64_t end = vim_chunk_unit_end(text, index, size);
          if (end > index + 1) {
            *target_offset = range.first_off + end - 1;
            return 1;
          }
          index = end;
        }
      }

      while (index < size && vim_is_space_byte(text.str[index])) {
        index += 1;
      }
      if (index < size) {
        uint64_t end = vim_chunk_unit_end(text, index, size);
        *target_offset = range.first_off + end - 1;
        return 1;
      }
    }

    if (candidate_line >= line_count) {
      break;
    }
    candidate_line += 1;
  }
  return 0;
}

static uint32_t vim_chunk_end_target(Arena* arena, EditorCtx* ctx,
                                     uint64_t cursor_offset, uint32_t repeat,
                                     uint64_t* target_offset) {
  if (repeat == 0) {
    repeat = 1;
  }
  uint64_t current = cursor_offset;
  for (uint32_t step = 0; step < repeat; step += 1) {
    uint64_t next = current;
    if (!vim_chunk_end_once(arena, ctx, current, &next)) {
      break;
    }
    if (next == current) {
      break;
    }
    current = next;
  }
  *target_offset = current;
  return 1;
}

static uint32_t vim_queue_chunk_end(EditorCtx* ctx, VimPluginState* vim,
                                    VimCommandQueue* queue, uint32_t repeat,
                                    uint32_t flags) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim chunk motion has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_chunk_end_target(scratch.arena, ctx,
                         cursors.array[index].cursor_off, repeat,
                         &targets[index]);
  }
  uint32_t result = vim_queue_move(vim, queue, targets, cursors.size, flags);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_chunk_left_once(Arena* arena, EditorCtx* ctx,
                                    uint64_t cursor_offset,
                                    uint64_t* target_offset) {
  uint64_t line = 0;
  uint64_t line_count = ed_line_count(ctx);
  if (!vim_get_current_line(ctx, cursor_offset, &line) ||
      line_count == 0) {
    return 0;
  }

  for (uint64_t candidate_line = line;;) {
    EditorOffsetRange range = {0};
    String8 text = {0};
    if (vim_get_line_range(ctx, candidate_line, &range)) {
      ed_string_at_range(arena, ctx, &range, &text);
      uint64_t size = range.last_off - range.first_off;
      if (text.size < size) {
        size = text.size;
      }
      if (text.str == 0) {
        size = 0;
      }

      uint64_t index = size;
      if (candidate_line == line) {
        if (cursor_offset <= range.first_off) {
          index = 0;
        } else if (cursor_offset < range.last_off) {
          index = cursor_offset - range.first_off;
        }
      }

      if (index < size && !vim_is_space_byte(text.str[index])) {
        uint64_t start = index;
        while (start > 0 && !vim_is_space_byte(text.str[start - 1])) {
          start -= 1;
        }
        if (start < index) {
          *target_offset = range.first_off + start;
          return 1;
        }
        index = start;
      }

      while (index > 0 && vim_is_space_byte(text.str[index - 1])) {
        index -= 1;
      }
      if (index > 0) {
        index -= 1;
        while (index > 0 && !vim_is_space_byte(text.str[index - 1])) {
          index -= 1;
        }
        *target_offset = range.first_off + index;
        return 1;
      }
    }

    if (candidate_line <= 1) {
      break;
    }
    candidate_line -= 1;
  }
  return 0;
}

static uint32_t vim_chunk_left_target(Arena* arena, EditorCtx* ctx,
                                      uint64_t cursor_offset,
                                      uint32_t repeat,
                                      uint64_t* target_offset) {
  if (repeat == 0) {
    repeat = 1;
  }
  uint64_t current = cursor_offset;
  for (uint32_t step = 0; step < repeat; step += 1) {
    uint64_t next = current;
    if (!vim_chunk_left_once(arena, ctx, current, &next)) {
      break;
    }
    if (next == current) {
      break;
    }
    current = next;
  }
  *target_offset = current;
  return 1;
}

static uint32_t vim_queue_chunk_left(EditorCtx* ctx, VimPluginState* vim,
                                     VimCommandQueue* queue, uint32_t repeat,
                                     uint32_t flags) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim chunk motion has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_chunk_left_target(scratch.arena, ctx,
                          cursors.array[index].cursor_off, repeat,
                          &targets[index]);
  }
  uint32_t result = vim_queue_move(vim, queue, targets, cursors.size, flags);
  scratch_end(scratch);
  return result;
}

static VimFindTarget vim_find_target_on_line(Arena* arena, EditorCtx* ctx,
                                             uint64_t cursor_offset,
                                             char wanted,
                                             VimFindDirection direction,
                                             VimFindKind kind) {
  VimFindTarget result = {0};
  uint64_t line = 0;
  EditorOffsetRange line_range = {0};
  String8 line_text = {0};

  if (!vim_get_current_line(ctx, cursor_offset, &line) ||
      !vim_get_line_range(ctx, line, &line_range)) {
    return result;
  }
  ed_string_at_range(arena, ctx, &line_range, &line_text);
  if (line_text.size == 0 || line_text.str == 0) {
    return result;
  }

  uint64_t line_size = line_range.last_off - line_range.first_off;
  if (line_text.size < line_size) {
    line_size = line_text.size;
  }
  if (line_size == 0) {
    return result;
  }

  if (direction == VIM_FIND_Forward) {
    uint64_t start = line_range.first_off;
    if (cursor_offset >= line_range.first_off) {
      if (cursor_offset >= line_range.last_off) {
        return result;
      }
      start = cursor_offset + 1;
    }
    if (start < line_range.first_off) {
      start = line_range.first_off;
    }
    if (start < line_range.last_off) {
      uint64_t index = start - line_range.first_off;
      for (; index < line_size; index += 1) {
        if (line_text.str[index] == wanted) {
          result.found = 1;
          result.raw_offset = line_range.first_off + index;
          break;
        }
      }
    }
  } else {
    if (cursor_offset <= line_range.first_off) {
      return result;
    }
    uint64_t start = cursor_offset - 1;
    if (start >= line_range.last_off) {
      start = line_range.last_off - 1;
    }
    if (start >= line_range.first_off) {
      uint64_t index = start - line_range.first_off;
      if (index >= line_size) {
        index = line_size - 1;
      }
      for (;;) {
        if (line_text.str[index] == wanted) {
          result.found = 1;
          result.raw_offset = line_range.first_off + index;
          break;
        }
        if (index == 0) {
          break;
        }
        index -= 1;
      }
    }
  }

  if (!result.found) {
    return result;
  }
  result.target_offset = result.raw_offset;
  if (kind == VIM_FIND_Till) {
    if (direction == VIM_FIND_Forward) {
      if (result.raw_offset == 0) {
        result.found = 0;
      } else {
        result.target_offset = result.raw_offset - 1;
      }
    } else {
      if (result.raw_offset == (uint64_t)-1) {
        result.found = 0;
      } else {
        result.target_offset = result.raw_offset + 1;
      }
    }
  }
  return result;
}

static uint32_t vim_find_target(Arena* arena, EditorCtx* ctx,
                                uint64_t cursor_offset, char wanted,
                                VimFindDirection direction, VimFindKind kind,
                                uint32_t occurrence_count,
                                uint64_t* target_offset) {
  if (occurrence_count == 0) {
    occurrence_count = 1;
  }

  uint64_t search_from = cursor_offset;
  uint64_t raw_offset = 0;
  for (uint32_t occurrence = 0; occurrence < occurrence_count; occurrence += 1) {
    VimFindTarget match = vim_find_target_on_line(
        arena, ctx, search_from, wanted, direction, VIM_FIND_Character);
    if (!match.found) {
      return 0;
    }
    raw_offset = match.raw_offset;
    search_from = raw_offset;
  }

  if (kind == VIM_FIND_Character) {
    *target_offset = raw_offset;
  } else if (direction == VIM_FIND_Forward) {
    if (raw_offset == 0) {
      return 0;
    }
    *target_offset = raw_offset - 1;
  } else {
    if (raw_offset == (uint64_t)-1) {
      return 0;
    }
    *target_offset = raw_offset + 1;
  }
  return 1;
}

static void vim_update_visual_line_selection(EditorCtx* ctx,
                                             VimPluginState* vim) {
  if (vim->mode != VIM_MODE_Visual || !vim->visual_linewise ||
      !vim->visual_anchor_valid) {
    return;
  }

  Temp scratch = scratch_begin(vim->storage);
  uint64_t current_offset = 0;
  if (!vim_get_single_cursor(scratch.arena, ctx, &current_offset)) {
    scratch_end(scratch);
    return;
  }

  uint64_t origin_line = 0;
  uint64_t current_line = 0;
  if (!vim_get_current_line(ctx, vim->visual_anchor_offset, &origin_line) ||
      !vim_get_current_line(ctx, current_offset, &current_line)) {
    scratch_end(scratch);
    return;
  }

  VimCommandQueue queue = {0};
  uint32_t below = current_line >= origin_line;
  vim_queue_simple(vim, &queue, ED_SelectionClearSelections, 0);
  vim_queue_move(vim, &queue, &vim->visual_anchor_offset, 1, 0);
  vim_queue_simple(vim, &queue,
                   below ? ED_NavBeginningOfLine : ED_NavEndOfLine, 0);
  vim_queue_move(vim, &queue, &current_offset, 1, ED_FLG_UpdateSelection);
  vim_queue_simple(vim, &queue,
                   below ? ED_NavEndOfLine : ED_NavBeginningOfLine,
                   ED_FLG_UpdateSelection);
  vim_flush_commands(ctx, &queue, 1);
  scratch_end(scratch);
}

static void vim_sync_editor_selection(EditorCtx* ctx, VimPluginState* vim) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  ed_cursor_ranges(scratch.arena, ctx, &cursors);

  uint32_t has_single_selection = 0;
  uint64_t selection_anchor = 0;
  if (cursors.size == 1 &&
      cursors.array[0].sel.first_off != cursors.array[0].sel.last_off) {
    has_single_selection = 1;
    selection_anchor = cursors.array[0].sel.first_off;
  }

  if (vim->mode == VIM_MODE_Command && has_single_selection) {
    vim->mode = VIM_MODE_Visual;
    vim->visual_linewise = 0;
    vim->visual_anchor_valid = 1;
    vim->visual_from_editor_selection = 1;
    vim->visual_anchor_offset = selection_anchor;
    vim_clear_pending(vim);
    vim_clear_count(vim);
  } else if (vim->mode == VIM_MODE_Visual &&
             vim->visual_from_editor_selection && !has_single_selection) {
    vim_set_mode(vim, VIM_MODE_Command);
    vim_clear_pending(vim);
    vim_clear_count(vim);
  }

  scratch_end(scratch);
}

static uint32_t vim_current_character(Arena* arena, EditorCtx* ctx,
                                      uint64_t offset, char* result) {
  uint64_t content_size = ed_content_byte_count(ctx);
  if (offset >= content_size) {
    return 0;
  }
  if (offset == (uint64_t)-1) {
    return 0;
  }
  EditorOffsetRange range = {0};
  range.first_off = offset;
  range.last_off = offset + 1;
  String8 text = {0};
  ed_string_at_range(arena, ctx, &range, &text);
  if (text.size != 1 || text.str == 0) {
    return 0;
  }
  *result = text.str[0];
  return 1;
}

static uint32_t vim_queue_operator_finish(EditorCtx* ctx, VimPluginState* vim,
                                          VimCommandQueue* queue,
                                          VimOperatorKind operator_kind,
                                          uint64_t* base_offsets,
                                          uint64_t base_count) {
  if (operator_kind == VIM_OPERATOR_Yank) {
    if (!vim_queue_simple(vim, queue, ED_RequestClipboardCopy, 0) ||
        !vim_queue_simple(vim, queue, ED_SelectionClearSelections, 0) ||
        !vim_queue_move(vim, queue, base_offsets, base_count, 0)) {
      return 0;
    }
    vim_set_mode(vim, VIM_MODE_Command);
  } else {
    if (!vim_queue_simple(vim, queue, ED_DelDeleteChar, 0)) {
      return 0;
    }
    if (operator_kind == VIM_OPERATOR_Change) {
      vim_set_mode(vim, VIM_MODE_Insert);
    } else {
      vim_set_mode(vim, VIM_MODE_Command);
    }
  }
  (void)ctx;
  return 1;
}

static uint32_t vim_queue_operator_motion(EditorCtx* ctx, VimPluginState* vim,
                                          VimCommandQueue* queue,
                                          VimOperatorKind operator_kind,
                                          EditorCommands motion,
                                          uint32_t motion_count,
                                          uint32_t include_matching_end) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim operation has no cursor"));
    return 0;
  }
  uint64_t* base_offsets = vim_copy_cursor_offsets(scratch.arena, &cursors);
  if (base_offsets == 0) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim could not snapshot cursor positions"));
    return 0;
  }
  if (motion_count == 0) {
    motion_count = 1;
  }

  for (uint32_t index = 0; index < motion_count; index += 1) {
    if (!vim_queue_simple(vim, queue, motion, ED_FLG_UpdateSelection)) {
      scratch_end(scratch);
      return 0;
    }
  }

  if (include_matching_end) {
    char current = 0;
    if (cursors.size == 1 &&
        vim_current_character(scratch.arena, ctx, cursors.array[0].cursor_off,
                              &current)) {
      EditorCommands extension = ED_NavRight;
      uint32_t has_extension = 0;
      if (current == '(' || current == '[' || current == '{') {
        extension = ED_NavRight;
        has_extension = 1;
      } else if (current == ')' || current == ']' || current == '}') {
        extension = ED_NavLeft;
        has_extension = 1;
      }
      if (has_extension &&
          vim_queue_simple(vim, queue, extension, ED_FLG_UpdateSelection) == 0) {
        scratch_end(scratch);
        return 0;
      }
    }
  }

  uint32_t result = vim_queue_operator_finish(ctx, vim, queue, operator_kind,
                                              base_offsets, cursors.size);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_operator_to_offsets(EditorCtx* ctx,
                                              VimPluginState* vim,
                                              VimCommandQueue* queue,
                                              VimOperatorKind operator_kind,
                                              uint64_t* target_offsets,
                                              uint64_t target_count,
                                              uint32_t add_first_nonempty) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors) ||
      cursors.size != target_count) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim absolute motion requires matching cursors"));
    return 0;
  }
  uint64_t* base_offsets = vim_copy_cursor_offsets(scratch.arena, &cursors);
  if (base_offsets == 0) {
    scratch_end(scratch);
    return 0;
  }
  if (!vim_queue_move(vim, queue, target_offsets, target_count,
                      ED_FLG_UpdateSelection)) {
    scratch_end(scratch);
    return 0;
  }
  if (add_first_nonempty &&
      !vim_queue_simple(vim, queue, ED_NavFirstNonemptyOfLine,
                        ED_FLG_UpdateSelection)) {
    scratch_end(scratch);
    return 0;
  }
  uint32_t result = vim_queue_operator_finish(ctx, vim, queue, operator_kind,
                                              base_offsets, cursors.size);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_operator_to_content(EditorCtx* ctx,
                                              VimPluginState* vim,
                                              VimCommandQueue* queue,
                                              VimOperatorKind operator_kind,
                                              EditorCommands motion) {
  return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                   motion, 1, 0);
}

static uint32_t vim_queue_operator_word_right(EditorCtx* ctx,
                                                VimPluginState* vim,
                                                VimCommandQueue* queue,
                                                VimOperatorKind operator_kind,
                                                uint32_t repeat) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim operation has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_word_right_target(scratch.arena, ctx, cursors.array[index].cursor_off,
                          repeat, &targets[index]);
  }
  uint32_t result = vim_queue_operator_to_offsets(
      ctx, vim, queue, operator_kind, targets, cursors.size, 0);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_operator_word_end(EditorCtx* ctx,
                                             VimPluginState* vim,
                                             VimCommandQueue* queue,
                                             VimOperatorKind operator_kind,
                                             uint32_t repeat) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim operation has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_word_end_target(scratch.arena, ctx, cursors.array[index].cursor_off,
                        repeat, &targets[index]);
  }
  uint32_t result = vim_queue_operator_to_offsets(
      ctx, vim, queue, operator_kind, targets, cursors.size, 0);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_operator_chunk_end(EditorCtx* ctx,
                                              VimPluginState* vim,
                                              VimCommandQueue* queue,
                                              VimOperatorKind operator_kind,
                                              uint32_t repeat) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim operation has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_chunk_end_target(scratch.arena, ctx, cursors.array[index].cursor_off,
                         repeat, &targets[index]);
  }
  uint32_t result = vim_queue_operator_to_offsets(
      ctx, vim, queue, operator_kind, targets, cursors.size, 0);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_operator_chunk_left(EditorCtx* ctx,
                                               VimPluginState* vim,
                                               VimCommandQueue* queue,
                                               VimOperatorKind operator_kind,
                                               uint32_t repeat) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim operation has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    vim_chunk_left_target(scratch.arena, ctx, cursors.array[index].cursor_off,
                          repeat, &targets[index]);
  }
  uint32_t result = vim_queue_operator_to_offsets(
      ctx, vim, queue, operator_kind, targets, cursors.size, 0);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_delete_word_with_spacing(EditorCtx* ctx,
                                                   VimPluginState* vim,
                                                   VimCommandQueue* queue,
                                                   uint32_t repeat) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors) || cursors.size != 1) {
    scratch_end(scratch);
    return 0;
  }
  if (repeat == 0) {
    repeat = 1;
  }

  uint64_t current = cursors.array[0].cursor_off;
  for (uint32_t step = 0; step < repeat; step += 1) {
    uint64_t line = 0;
    EditorOffsetRange range = {0};
    String8 text = {0};
    uint32_t spaces = 0;
    if (!vim_get_current_line(ctx, current, &line) ||
        !vim_get_line_range(ctx, line, &range)) {
      scratch_end(scratch);
      return 0;
    }
    ed_string_at_range(scratch.arena, ctx, &range, &text);
    uint64_t size = range.last_off - range.first_off;
    if (text.size < size) {
      size = text.size;
    }
    if (text.str == 0) {
      size = 0;
    }
    uint64_t index = current <= range.first_off
                         ? 0
                         : current >= range.last_off
                               ? size
                               : current - range.first_off;
    if (index < size && !vim_is_space_byte(text.str[index])) {
      index = vim_word_unit_end(text, index, size);
      while (index < size && vim_is_space_byte(text.str[index])) {
        if (spaces < VIM_REPEAT_LIMIT) {
          spaces += 1;
        }
        index += 1;
      }
    }

    if (!vim_queue_simple(vim, queue, ED_DelDeleteWord, 0)) {
      scratch_end(scratch);
      return 0;
    }
    if (spaces > 0 &&
        !vim_queue_repeated_simple(vim, queue, ED_DelDeleteChar, 0, spaces)) {
      scratch_end(scratch);
      return 0;
    }

    uint64_t next = current;
    if (!vim_word_right_once(scratch.arena, ctx, current, &next) ||
        next == current) {
      break;
    }
    current = next;
  }
  vim_set_mode(vim, VIM_MODE_Command);
  scratch_end(scratch);
  return 1;
}

static uint32_t vim_queue_delete_line_span(EditorCtx* ctx, VimPluginState* vim,
                                           VimCommandQueue* queue,
                                           uint64_t first_line,
                                           uint64_t line_count,
                                           uint32_t copy_first) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t cursor = 0;
  if (!vim_get_single_cursor(scratch.arena, ctx, &cursor)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Linewise Vim operation needs one cursor"));
    return 0;
  }
  EditorOffsetRange line_range = {0};
  uint64_t total_lines = ed_line_count(ctx);
  if (!vim_get_line_range(ctx, first_line, &line_range) || line_count == 0 ||
      first_line > total_lines) {
    scratch_end(scratch);
    return 0;
  }
  uint64_t available_lines = total_lines - first_line + 1;
  if (line_count > available_lines) {
    line_count = available_lines;
  }
  (void)cursor;
  if (copy_first && !vim_queue_simple(vim, queue, ED_RequestClipboardCopy, 0)) {
    scratch_end(scratch);
    return 0;
  }
  if (!vim_queue_simple(vim, queue, ED_SelectionClearSelections, 0) ||
      !vim_queue_move(vim, queue, &line_range.first_off, 1, 0)) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < line_count; index += 1) {
    uint32_t flags = index + 1 < line_count ? ED_FLG_SuppressHistory : 0;
    if (!vim_queue_simple(vim, queue, ED_DelDeleteLine, flags)) {
      scratch_end(scratch);
      return 0;
    }
  }
  vim_set_mode(vim, VIM_MODE_Command);
  scratch_end(scratch);
  return 1;
}

static uint32_t vim_queue_delete_line_motion(EditorCtx* ctx, VimPluginState* vim,
                                             VimCommandQueue* queue,
                                             uint32_t move_down,
                                             uint32_t motion_count) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t cursor = 0;
  uint64_t line = 0;
  if (!vim_get_single_cursor(scratch.arena, ctx, &cursor) ||
      !vim_get_current_line(ctx, cursor, &line)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Linewise Vim operation needs one cursor"));
    return 0;
  }
  uint64_t lines = ed_line_count(ctx);
  uint64_t first_line = line;
  uint64_t last_line = line;
  if (move_down) {
    uint64_t delta = motion_count;
    if (delta > lines - line) {
      delta = lines - line;
    }
    last_line = line + delta;
  } else {
    uint64_t delta = motion_count;
    if (delta >= line) {
      first_line = 1;
    } else {
      first_line = line - delta;
    }
  }
  uint64_t count = last_line >= first_line ? last_line - first_line + 1 : 1;
  scratch_end(scratch);
  return vim_queue_delete_line_span(ctx, vim, queue,
                                    first_line, count, 0);
}

static uint32_t vim_queue_change_current_line(EditorCtx* ctx,
                                              VimPluginState* vim,
                                              VimCommandQueue* queue,
                                              uint32_t repeat) {
  for (uint32_t index = 0; index < repeat; index += 1) {
    if (!vim_queue_simple(vim, queue, ED_NavBeginningOfLine, 0) ||
        !vim_queue_simple(vim, queue, ED_NavEndOfLine, ED_FLG_UpdateSelection) ||
        !vim_queue_simple(vim, queue, ED_DelDeleteChar, 0)) {
      return 0;
    }
  }
  vim_set_mode(vim, VIM_MODE_Insert);
  (void)ctx;
  return 1;
}

static uint32_t vim_queue_tail_edit(VimPluginState* vim,
                                    VimCommandQueue* queue,
                                    uint32_t change_to_insert) {
  if (!vim_queue_simple(vim, queue, ED_NavEndOfLine,
                        ED_FLG_UpdateSelection) ||
      !vim_queue_simple(vim, queue, ED_DelDeleteChar, 0)) {
    return 0;
  }
  if (change_to_insert) {
    vim_set_mode(vim, VIM_MODE_Insert);
  } else {
    vim_set_mode(vim, VIM_MODE_Command);
  }
  return 1;
}

static uint32_t vim_queue_normal_x(VimPluginState* vim,
                                   VimCommandQueue* queue,
                                   uint32_t repeat) {
  for (uint32_t index = 0; index < repeat; index += 1) {
    if (!vim_queue_simple(vim, queue, ED_NavRight, ED_FLG_UpdateSelection) ||
        !vim_queue_simple(vim, queue, ED_RequestClipboardCut, 0)) {
      return 0;
    }
  }
  return 1;
}

static uint32_t vim_queue_find_action(EditorCtx* ctx, VimPluginState* vim,
                                      VimCommandQueue* queue,
                                      VimOperatorKind operator_kind,
                                      VimFindKind find_kind,
                                      VimFindDirection direction,
                                      char wanted, uint32_t occurrence_count,
                                      uint32_t update_selection) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    vim_warn_multiple_cursor(str8_lit("Vim find has no cursor"));
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  uint64_t* bases = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0 || bases == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    bases[index] = cursors.array[index].cursor_off;
    if (!vim_find_target(scratch.arena, ctx, bases[index], wanted,
                         direction, find_kind, occurrence_count,
                         &targets[index])) {
      scratch_end(scratch);
      feed_queue_warning(str8_lit("Vim find target was not found"));
      return 0;
    }
  }

  if (operator_kind != VIM_OPERATOR_None &&
      direction == VIM_FIND_Forward) {
    for (uint64_t index = 0; index < cursors.size; index += 1) {
      if (targets[index] == (uint64_t)-1) {
        scratch_end(scratch);
        feed_queue_warning(str8_lit("Vim find target was not found"));
        return 0;
      }
      targets[index] += 1;
    }
  }

  uint32_t result = 1;
  if (operator_kind == VIM_OPERATOR_None) {
    result = vim_queue_move(vim, queue, targets, cursors.size,
                            update_selection ? ED_FLG_UpdateSelection : 0);
  } else {
    result = vim_queue_move(vim, queue, targets, cursors.size,
                            ED_FLG_UpdateSelection);
    if (result && operator_kind == VIM_OPERATOR_Yank) {
      result = vim_queue_simple(vim, queue, ED_RequestClipboardCopy, 0) &&
               vim_queue_simple(vim, queue, ED_SelectionClearSelections, 0) &&
               vim_queue_move(vim, queue, bases, cursors.size, 0);
      if (result) {
        vim_set_mode(vim, VIM_MODE_Command);
      }
    } else if (result) {
      result = vim_queue_simple(vim, queue, ED_DelDeleteChar, 0);
      if (result) {
        vim_set_mode(vim, operator_kind == VIM_OPERATOR_Change
                              ? VIM_MODE_Insert : VIM_MODE_Command);
      }
    }
  }
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_normal_motion(VimPluginState* vim,
                                        VimCommandQueue* queue,
                                        char character,
                                        uint32_t repeat) {
  EditorCommands command = ED_NavLeft;
  uint32_t flags = 0;
  switch (character) {
    case 'h': command = ED_NavLeft; break;
    case 'j': command = ED_NavLineDown; break;
    case 'k': command = ED_NavLineUp; break;
    case 'l': command = ED_NavRight; break;
    case 'H': command = ED_NavCursorTopScreen; flags = ED_FLG_ResetCamera; break;
    case 'M': command = ED_NavCursorCenterScreen; flags = ED_FLG_ResetCamera; break;
    case 'L': command = ED_NavCursorBottomScreen; flags = ED_FLG_ResetCamera; break;
    case '^': command = ED_NavFirstNonemptyOfLine; break;
    case '$': command = ED_NavEndOfLine; break;
    case 'w': command = ED_NavWordRight; break;
    case 'e': command = ED_NavWordEnd; break;
    case 'W':
    case 'E': command = ED_NavChunkRight; break;
    case 'b': command = ED_NavWordLeft; break;
    case 'B': command = ED_NavChunkLeft; break;
    case '{': command = ED_NavEmptyBlockUp; break;
    case '}': command = ED_NavEmptyBlockDown; break;
    case '%': command = ED_NavMatchingEncloser; break;
    default: return 0;
  }
  (void)repeat;
  return vim_queue_simple(vim, queue, command, flags);
}

static uint32_t vim_queue_normal_underscore(VimPluginState* vim,
                                            VimCommandQueue* queue,
                                            uint32_t count) {
  if (count > 1) {
    if (!vim_queue_repeated_simple(vim, queue, ED_NavLineDown, 0,
                                   count - 1)) {
      return 0;
    }
  }
  return vim_queue_simple(vim, queue, ED_NavFirstNonemptyOfLine, 0);
}

static uint32_t vim_queue_goto_line(EditorCtx* ctx, VimPluginState* vim,
                                    VimCommandQueue* queue, uint32_t line_number,
                                    uint32_t update_selection) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t line_count = ed_line_count(ctx);
  if (line_count == 0) {
    scratch_end(scratch);
    return 0;
  }
  uint64_t line = line_number;
  if (line > line_count) {
    line = line_count;
  }
  EditorOffsetRange range = {0};
  if (!vim_get_line_range(ctx, line, &range)) {
    scratch_end(scratch);
    return 0;
  }
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors)) {
    scratch_end(scratch);
    return 0;
  }
  uint64_t* targets = (uint64_t*)vim_arena_array(
      scratch.arena, sizeof(uint64_t), cursors.size,
      FRED_Max(8, FRED_AlignOf(uint64_t)), 0);
  if (targets == 0) {
    scratch_end(scratch);
    return 0;
  }
  for (uint64_t index = 0; index < cursors.size; index += 1) {
    targets[index] = range.first_off;
  }
  uint32_t flags = update_selection ? ED_FLG_UpdateSelection : 0;
  uint32_t result = vim_queue_move(vim, queue, targets, cursors.size, flags) &&
                    vim_queue_simple(vim, queue,
                                     ED_NavFirstNonemptyOfLine, flags);
  scratch_end(scratch);
  return result;
}

static uint32_t vim_queue_operator_motion_character(EditorCtx* ctx,
                                                     VimPluginState* vim,
                                                     VimCommandQueue* queue,
                                                     VimOperatorKind operator_kind,
                                                     char character,
                                                     uint32_t count,
                                                     uint32_t had_count) {
  switch (character) {
    case 'h':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavLeft, count, 0);
    case 'l':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavRight, count, 0);
    case 'H':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavCursorTopScreen, count, 0);
    case 'M':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavCursorCenterScreen, count, 0);
    case 'L':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavCursorBottomScreen, count, 0);
    case '^':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavFirstNonemptyOfLine, 1, 0);
    case '$':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavEndOfLine, 1, 0);
    case '0':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavBeginningOfLine, 1, 0);
    case '%':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavMatchingEncloser, 1, 1);
    case '{':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavEmptyBlockUp, count, 0);
    case '}':
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavEmptyBlockDown, count, 0);
    case 'w':
      if (operator_kind == VIM_OPERATOR_Delete) {
        if (vim_queue_delete_word_with_spacing(ctx, vim, queue, count)) {
          return 1;
        }
        return vim_queue_operator_word_right(ctx, vim, queue, operator_kind,
                                             count);
      }
      if (operator_kind == VIM_OPERATOR_Change) {
        return vim_queue_operator_word_end(ctx, vim, queue, operator_kind,
                                           count);
      }
      return vim_queue_operator_word_right(ctx, vim, queue, operator_kind,
                                           count);
    case 'e':
      return vim_queue_operator_word_end(ctx, vim, queue, operator_kind, count);
    case 'W':
      if (operator_kind == VIM_OPERATOR_Delete) {
        return vim_queue_repeated_simple(vim, queue, ED_DelDeleteChunk, 0, count);
      }
      if (operator_kind == VIM_OPERATOR_Change) {
        if (!vim_queue_repeated_simple(vim, queue, ED_DelDeleteChunk, 0, count)) {
          return 0;
        }
        vim_set_mode(vim, VIM_MODE_Insert);
        return 1;
      }
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavChunkRight, count, 0);
    case 'E':
      return vim_queue_operator_chunk_end(ctx, vim, queue, operator_kind, count);
    case 'b':
      if (operator_kind == VIM_OPERATOR_Delete) {
        return vim_queue_repeated_simple(vim, queue, ED_DelBackspaceWord, 0, count);
      }
      if (operator_kind == VIM_OPERATOR_Change) {
        if (!vim_queue_repeated_simple(vim, queue, ED_DelBackspaceWord, 0, count)) {
          return 0;
        }
        vim_set_mode(vim, VIM_MODE_Insert);
        return 1;
      }
      return vim_queue_operator_motion(ctx, vim, queue, operator_kind,
                                       ED_NavWordLeft, count, 0);
    case 'B':
      return vim_queue_operator_chunk_left(ctx, vim, queue, operator_kind,
                                           count);
    case 'j':
      if (operator_kind == VIM_OPERATOR_Delete) {
        return vim_queue_delete_line_motion(ctx, vim, queue, 1, count);
      }
      feed_queue_warning(str8_lit("Vim yank/change with j is not implemented"));
      return 0;
    case 'k':
      if (operator_kind == VIM_OPERATOR_Delete) {
        return vim_queue_delete_line_motion(ctx, vim, queue, 0, count);
      }
      feed_queue_warning(str8_lit("Vim yank/change with k is not implemented"));
      return 0;
    case 'G':
      if (had_count) {
        Temp scratch = scratch_begin(vim->storage);
        uint64_t cursor = 0;
        uint64_t line = 0;
        if (!vim_get_single_cursor(scratch.arena, ctx, &cursor) ||
            !vim_get_current_line(ctx, cursor, &line)) {
          scratch_end(scratch);
          vim_warn_multiple_cursor(str8_lit("Counted G requires one cursor"));
          return 0;
        }
        (void)line;
        EditorOffsetRange range = {0};
        uint64_t line_count = ed_line_count(ctx);
        uint64_t wanted_line = count;
        if (wanted_line > line_count) {
          wanted_line = line_count;
        }
        if (!vim_get_line_range(ctx, wanted_line, &range)) {
          scratch_end(scratch);
          return 0;
        }
        uint64_t target = range.first_off;
        scratch_end(scratch);
        return vim_queue_operator_to_offsets(
            ctx, vim, queue, operator_kind, &target, 1, 1);
      }
      return vim_queue_operator_to_content(ctx, vim, queue, operator_kind,
                                           ED_NavContentEnd);
    default:
      break;
  }
  feed_queue_warning(str8_lit("Unsupported Vim operator motion"));
  return 0;
}

static uint32_t vim_queue_inner_word_change(EditorCtx* ctx,
                                            VimPluginState* vim,
                                            VimCommandQueue* queue,
                                            uint32_t repeat) {
  (void)ctx;
  if (repeat == 0) {
    repeat = 1;
  }
  if (!vim_queue_simple(vim, queue, ED_NavWordStart, 0) ||
      !vim_queue_repeated_simple(vim, queue, ED_NavWordEnd,
                                 ED_FLG_UpdateSelection, repeat) ||
      !vim_queue_simple(vim, queue, ED_DelDeleteChar, 0)) {
    return 0;
  }
  vim_set_mode(vim, VIM_MODE_Insert);
  return 1;
}

static uint32_t vim_start_visual_character(EditorCtx* ctx,
                                           VimPluginState* vim,
                                           VimCommandQueue* queue) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t cursor = 0;
  if (!vim_get_single_cursor(scratch.arena, ctx, &cursor)) {
    scratch_end(scratch);
    feed_queue_warning(str8_lit("Multiple cursors are not supported in VISUAL mode"));
    return 0;
  }
  uint64_t line = 0;
  EditorOffsetRange line_range = {0};
  if (!vim_get_current_line(ctx, cursor, &line) ||
      !vim_get_line_range(ctx, line, &line_range)) {
    scratch_end(scratch);
    return 0;
  }
  vim_set_mode(vim, VIM_MODE_Visual);
  vim->visual_linewise = 0;
  vim->visual_anchor_valid = 1;
  vim->visual_from_editor_selection = 0;
  vim->visual_anchor_offset = cursor;
  if (!vim_queue_simple(vim, queue, ED_SelectionClearSelections, 0)) {
    scratch_end(scratch);
    return 0;
  }
  if (cursor < line_range.last_off) {
    uint64_t target = cursor + 1;
    if (!vim_queue_move(vim, queue, &target, 1, ED_FLG_UpdateSelection)) {
      scratch_end(scratch);
      return 0;
    }
  }
  scratch_end(scratch);
  return 1;
}

static uint32_t vim_start_visual_line(EditorCtx* ctx,
                                      VimPluginState* vim) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t cursor = 0;
  if (!vim_get_single_cursor(scratch.arena, ctx, &cursor)) {
    scratch_end(scratch);
    feed_queue_warning(str8_lit("Multiple cursors are not supported in VISUAL LINE mode"));
    return 0;
  }
  vim_set_mode(vim, VIM_MODE_Visual);
  vim->visual_linewise = 1;
  vim->visual_anchor_valid = 1;
  vim->visual_from_editor_selection = 0;
  vim->visual_anchor_offset = cursor;
  scratch_end(scratch);
  return 1;
}

static uint32_t vim_process_normal_operator_char(EditorCtx* ctx,
                                                 VimPluginState* vim,
                                                 VimCommandQueue* queue,
                                                 VimOperatorKind operator_kind,
                                                 char character,
                                                 uint32_t count,
                                                 uint32_t* pending_only) {
  *pending_only = 0;
  switch (character) {
    case 'f':
      if (operator_kind == VIM_OPERATOR_Change) {
        feed_queue_warning(str8_lit("cf is not implemented; cF and cT are supported"));
        return 0;
      }
      vim->pending = VIM_PENDING_OperatorFind;
      vim->operator_kind = operator_kind;
      vim->find_kind = VIM_FIND_Character;
      vim->find_direction = VIM_FIND_Forward;
      *pending_only = 1;
      return 1;
    case 'F':
      vim->pending = VIM_PENDING_OperatorFind;
      vim->operator_kind = operator_kind;
      vim->find_kind = VIM_FIND_Character;
      vim->find_direction = VIM_FIND_Backward;
      *pending_only = 1;
      return 1;
    case 't':
      if (operator_kind == VIM_OPERATOR_Change) {
        feed_queue_warning(str8_lit("ct is not implemented; cF and cT are supported"));
        return 0;
      }
      vim->pending = VIM_PENDING_OperatorFind;
      vim->operator_kind = operator_kind;
      vim->find_kind = VIM_FIND_Till;
      vim->find_direction = VIM_FIND_Forward;
      *pending_only = 1;
      return 1;
    case 'T':
      vim->pending = VIM_PENDING_OperatorFind;
      vim->operator_kind = operator_kind;
      vim->find_kind = VIM_FIND_Till;
      vim->find_direction = VIM_FIND_Backward;
      *pending_only = 1;
      return 1;
    case 'g':
      vim->pending = VIM_PENDING_OperatorG;
      vim->operator_kind = operator_kind;
      *pending_only = 1;
      return 1;
    case 'i':
      if (operator_kind == VIM_OPERATOR_Change) {
        vim->pending = VIM_PENDING_InnerWord;
        vim->operator_kind = operator_kind;
        *pending_only = 1;
        return 1;
      }
      feed_queue_warning(str8_lit("Only ciw is implemented for inner text"));
      return 0;
    case 'd':
      if (operator_kind == VIM_OPERATOR_Delete) {
        Temp scratch = scratch_begin(vim->storage);
        uint64_t cursor = 0;
        uint64_t line = 0;
        if (!vim_get_single_cursor(scratch.arena, ctx, &cursor) ||
            !vim_get_current_line(ctx, cursor, &line)) {
          scratch_end(scratch);
          vim_warn_multiple_cursor(str8_lit("dd requires one cursor"));
          return 0;
        }
        scratch_end(scratch);
        return vim_queue_delete_line_span(ctx, vim, queue, line, count, 1);
      }
      feed_queue_warning(str8_lit("Repeated yank/change is not implemented"));
      return 0;
    case 'y':
      if (operator_kind == VIM_OPERATOR_Yank) {
        if (!vim_queue_simple(vim, queue, ED_RequestClipboardCopy, 0)) {
          return 0;
        }
        vim_set_mode(vim, VIM_MODE_Command);
        return 1;
      }
      feed_queue_warning(str8_lit("Repeated delete/change is not implemented"));
      return 0;
    case 'c':
      if (operator_kind == VIM_OPERATOR_Change) {
        return vim_queue_change_current_line(ctx, vim, queue, count);
      }
      feed_queue_warning(str8_lit("Repeated delete/yank is not implemented"));
      return 0;
    default:
      break;
  }
  return vim_queue_operator_motion_character(ctx, vim, queue,
                                             operator_kind, character, count,
                                             vim->count_active);
}

static void vim_process_normal(EditorCtx* ctx, VimPluginState* vim,
                               char character) {
  VimCommandQueue queue = {0};
  VimPendingKind pending = vim->pending;
  VimOperatorKind pending_operator = vim->operator_kind;
  VimFindKind pending_find_kind = vim->find_kind;
  VimFindDirection pending_find_direction = vim->find_direction;
  uint32_t action = 0;
  uint32_t action_repeat = 1;

  if (vim_is_count_digit(vim, character)) {
    vim_append_count(vim, (uint32_t)(character - '0'));
    return;
  }

  vim_clear_pending(vim);

  if (pending == VIM_PENDING_ReplaceCharacter) {
    action_repeat = vim_take_count(vim);
    String8 replacement = str8(&character, 1);
    if (!vim_queue_command(vim, &queue, ED_InsReplace, 0,
                           replacement, (String8Array){0},
                           (EditorOffsetArray){0})) {
      vim_clear_count(vim);
      return;
    }
    action = 1;
  } else if (pending == VIM_PENDING_Find ||
             pending == VIM_PENDING_OperatorFind) {
    action_repeat = vim_take_count(vim);
    VimOperatorKind op = pending == VIM_PENDING_OperatorFind
                           ? pending_operator : VIM_OPERATOR_None;
    if (!vim_queue_find_action(ctx, vim, &queue, op, pending_find_kind,
                               pending_find_direction, character,
                               action_repeat, 0)) {
      vim_clear_count(vim);
      return;
    }
    action_repeat = 1;
    action = 1;
  } else if (pending == VIM_PENDING_InnerWord) {
    if (character != 'w') {
      vim_clear_count(vim);
      feed_queue_warning(str8_lit("Expected w after ci"));
      return;
    }
    action_repeat = vim_take_count(vim);
    if (!vim_queue_inner_word_change(ctx, vim, &queue, action_repeat)) {
      return;
    }
    action_repeat = 1;
    action = 1;
  } else if (pending == VIM_PENDING_G) {
    if (character != 'g') {
      vim_clear_count(vim);
      return;
    }
    uint32_t had_count = vim->count_active;
    uint32_t line_number = vim_take_count(vim);
    action_repeat = 1;
    if (!had_count) {
      if (!vim_queue_simple(vim, &queue, ED_NavContentBeginning, 0)) {
        return;
      }
    } else if (!vim_queue_goto_line(ctx, vim, &queue, line_number, 0)) {
      return;
    }
    action = 1;
  } else if (pending == VIM_PENDING_Z) {
    if (character == 'Z') {
      action_repeat = vim_take_count(vim);
      if (!vim_queue_simple(vim, &queue, ED_SaveRequestSave, 0) ||
          !vim_queue_simple(vim, &queue, ED_CloseRequestClose, 0)) {
        return;
      }
      action = 1;
    } else if (character == 'Q') {
      action_repeat = vim_take_count(vim);
      if (!vim_queue_simple(vim, &queue, ED_CloseRequestClose, 0)) {
        return;
      }
      action = 1;
    } else {
      vim_clear_count(vim);
      return;
    }
  } else if (pending == VIM_PENDING_z) {
    if (character == 'z') {
      action_repeat = vim_take_count(vim);
      if (!vim_queue_simple(vim, &queue, ED_NavCenterCameraCursor, 0)) {
        return;
      }
      action = 1;
    } else {
      vim_clear_count(vim);
      return;
    }
  } else if (pending == VIM_PENDING_OperatorG) {
    if (character != 'g') {
      vim_clear_count(vim);
      return;
    }
    uint32_t had_count = vim->count_active;
    uint32_t line_number = vim_take_count(vim);
    action_repeat = 1;
    if (had_count) {
      EditorOffsetRange range = {0};
      uint64_t line_count = ed_line_count(ctx);
      if (line_number > line_count) {
        line_number = line_count;
      }
      if (!vim_get_line_range(ctx, line_number, &range)) {
        return;
      }
      uint64_t target = range.first_off;
      if (!vim_queue_operator_to_offsets(ctx, vim, &queue, pending_operator,
                                         &target, 1, 1)) {
        return;
      }
    } else if (!vim_queue_operator_to_content(ctx, vim, &queue,
                                             pending_operator,
                                             ED_NavContentBeginning)) {
      return;
    }
    action = 1;
  } else if (pending == VIM_PENDING_Operator) {
    uint32_t pending_only = 0;
    action_repeat = vim_count_or_one(vim);
    if (character == 'd' || character == 'y' || character == 'c' ||
        character == 'f' || character == 'F' || character == 't' ||
        character == 'T' || character == 'g' || character == 'i') {
      if (vim_process_normal_operator_char(ctx, vim, &queue,
                                           pending_operator, character,
                                           action_repeat, &pending_only)) {
        if (pending_only) {
          return;
        }
        vim_clear_count(vim);
        action_repeat = 1;
        action = 1;
      } else {
        vim_clear_count(vim);
        return;
      }
    } else {
      uint32_t had_count = vim->count_active;
      action_repeat = vim_take_count(vim);
      if (!vim_queue_operator_motion_character(ctx, vim, &queue,
                                               pending_operator, character,
                                               action_repeat, had_count)) {
        vim_clear_count(vim);
        return;
      }
      action_repeat = 1;
      action = 1;
    }
  } else {
    switch (character) {
      case '0':
        action_repeat = vim_take_count(vim);
        if (action_repeat != 1) {
          return;
        }
        if (!vim_queue_simple(vim, &queue, ED_NavBeginningOfLine, 0)) {
          return;
        }
        action = 1;
        break;
      case '^':
      case '$':
      case 'h':
      case 'j':
      case 'k':
      case 'l':
      case 'H':
      case 'M':
      case 'L':
      case 'w':
      case 'e':
      case 'W':
      case 'E':
      case 'b':
      case 'B':
      case '{':
      case '}':
      case '%':
        action_repeat = vim_take_count(vim);
        if (character == 'w') {
          if (!vim_queue_word_right(ctx, vim, &queue, action_repeat, 0)) {
            return;
          }
          action_repeat = 1;
        } else if (character == 'e') {
          if (!vim_queue_word_end(ctx, vim, &queue, action_repeat, 0)) {
            return;
          }
          action_repeat = 1;
        } else if (character == 'W') {
          if (!vim_queue_chunk_right(ctx, vim, &queue, action_repeat, 0)) {
            return;
          }
          action_repeat = 1;
        } else if (character == 'E') {
          if (!vim_queue_chunk_end(ctx, vim, &queue, action_repeat, 0)) {
            return;
          }
          action_repeat = 1;
        } else if (character == 'B') {
          if (!vim_queue_chunk_left(ctx, vim, &queue, action_repeat, 0)) {
            return;
          }
          action_repeat = 1;
        } else if (!vim_queue_normal_motion(vim, &queue, character,
                                            action_repeat)) {
          return;
        }
        action = 1;
        break;
      case '_':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_normal_underscore(vim, &queue, action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'G': {
        uint32_t had_count = vim->count_active;
        uint32_t count = vim_take_count(vim);
        if (had_count) {
          if (!vim_queue_goto_line(ctx, vim, &queue, count, 0)) {
            return;
          }
        } else if (!vim_queue_simple(vim, &queue, ED_NavContentEnd, 0)) {
          return;
        }
        action = 1;
      } break;
      case 'g':
        vim->pending = VIM_PENDING_G;
        return;
      case 'z':
        vim->pending = VIM_PENDING_z;
        return;
      case 'Z':
        vim->pending = VIM_PENDING_Z;
        return;
      case 'd':
        vim->pending = VIM_PENDING_Operator;
        vim->operator_kind = VIM_OPERATOR_Delete;
        return;
      case 'y':
        vim->pending = VIM_PENDING_Operator;
        vim->operator_kind = VIM_OPERATOR_Yank;
        return;
      case 'c':
        vim->pending = VIM_PENDING_Operator;
        vim->operator_kind = VIM_OPERATOR_Change;
        return;
      case 'i':
        vim_set_mode(vim, VIM_MODE_Insert);
        vim_clear_count(vim);
        return;
      case 'a':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Insert);
        if (!vim_queue_repeated_simple(vim, &queue,
                                       ED_NavRightNoNLAdvance, 0, 1)) {
          return;
        }
        action = 1;
        break;
      case 'I':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Insert);
        if (!vim_queue_simple(vim, &queue, ED_NavFirstNonemptyOfLine, 0)) {
          return;
        }
        action = 1;
        break;
      case 'A':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Insert);
        if (!vim_queue_simple(vim, &queue, ED_NavEndOfLine, 0)) {
          return;
        }
        action = 1;
        break;
      case 'o':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Insert);
        if (!vim_queue_repeated_simple(vim, &queue, ED_InsOpenLineBelow,
                                       0, action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'O':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Insert);
        if (!vim_queue_repeated_simple(vim, &queue, ED_InsOpenLineAbove,
                                       0, action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'R':
        vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Replace);
        return;
      case 'u':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Command);
        if (!vim_queue_repeated_simple(vim, &queue, ED_URTryUndo, 0,
                                       action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'x':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Command);
        if (!vim_queue_normal_x(vim, &queue, action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'D':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Command);
        if (!vim_queue_tail_edit(vim, &queue, 0)) {
          return;
        }
        action = 1;
        break;
      case 'C':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_tail_edit(vim, &queue, 1)) {
          return;
        }
        action = 1;
        break;
      case 'r':
        vim->pending = VIM_PENDING_ReplaceCharacter;
        return;
      case 'J':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_repeated_simple(vim, &queue, ED_SpecJoinLineBelow, 0,
                                       action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case '/':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_simple(vim, &queue, ED_FindRequestFind, 0)) {
          return;
        }
        action = 1;
        break;
      case '*':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_simple(vim, &queue, ED_FindRequestFindWithSeed, 0)) {
          return;
        }
        action = 1;
        break;
      case ':':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_simple(vim, &queue, ED_NavRequestGotoLine, 0)) {
          return;
        }
        action = 1;
        break;
      case 'p':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Command);
        if (!vim_queue_repeated_simple(vim, &queue, ED_RequestClipboardPaste,
                                       0, action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'P':
        action_repeat = vim_take_count(vim);
        vim_set_mode(vim, VIM_MODE_Command);
        if (!vim_queue_repeated_simple(vim, &queue,
                                       ED_RequestClipboardPasteBeforeCursor,
                                       0, action_repeat)) {
          return;
        }
        action_repeat = 1;
        action = 1;
        break;
      case 'v':
        vim_take_count(vim);
        if (!vim_start_visual_character(ctx, vim, &queue)) {
          vim_set_mode(vim, VIM_MODE_Command);
          return;
        }
        action = 1;
        break;
      case 'V':
        vim_take_count(vim);
        if (!vim_start_visual_line(ctx, vim)) {
          vim_set_mode(vim, VIM_MODE_Command);
          return;
        }
        action = 1;
        break;
      case 'f':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Character;
        vim->find_direction = VIM_FIND_Forward;
        return;
      case 'F':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Character;
        vim->find_direction = VIM_FIND_Backward;
        return;
      case 't':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Till;
        vim->find_direction = VIM_FIND_Forward;
        return;
      case 'T':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Till;
        vim->find_direction = VIM_FIND_Backward;
        return;
      default:
        vim_clear_count(vim);
        return;
    }
  }

  if (action) {
    vim_flush_commands(ctx, &queue, action_repeat);
  }
}

static uint32_t vim_visual_line_span(EditorCtx* ctx, VimPluginState* vim,
                                     uint64_t* first_line,
                                     uint64_t* line_count) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t current = 0;
  uint64_t origin_line = 0;
  uint64_t current_line = 0;
  if (!vim_get_single_cursor(scratch.arena, ctx, &current) ||
      !vim_get_current_line(ctx, vim->visual_anchor_offset, &origin_line) ||
      !vim_get_current_line(ctx, current, &current_line)) {
    scratch_end(scratch);
    return 0;
  }
  *first_line = origin_line < current_line ? origin_line : current_line;
  uint64_t last_line = origin_line > current_line ? origin_line : current_line;
  *line_count = last_line - *first_line + 1;
  scratch_end(scratch);
  return 1;
}

static void vim_process_visual(EditorCtx* ctx, VimPluginState* vim,
                               char character) {
  VimCommandQueue queue = {0};
  VimPendingKind pending = vim->pending;
  VimFindKind pending_find_kind = vim->find_kind;
  VimFindDirection pending_find_direction = vim->find_direction;
  if (vim->visual_from_editor_selection) {
    vim->visual_from_editor_selection = 0;
  }
  uint32_t action = 0;
  uint32_t action_repeat = 1;

  if (vim_is_count_digit(vim, character)) {
    vim_append_count(vim, (uint32_t)(character - '0'));
    return;
  }

  vim_clear_pending(vim);

  if (pending == VIM_PENDING_Find) {
    action_repeat = vim_take_count(vim);
    if (!vim_queue_find_action(ctx, vim, &queue, VIM_OPERATOR_None,
                               pending_find_kind, pending_find_direction,
                               character, action_repeat, 1)) {
      return;
    }
    action_repeat = 1;
    action = 1;
  } else if (pending == VIM_PENDING_G) {
    if (character != 'g') {
      vim_clear_count(vim);
      return;
    }
    uint32_t had_count = vim->count_active;
    action_repeat = vim_take_count(vim);
    if (had_count) {
      if (!vim_queue_goto_line(ctx, vim, &queue, action_repeat, 1)) {
        return;
      }
      action_repeat = 1;
    } else if (!vim_queue_simple(vim, &queue, ED_NavContentBeginning,
                                 ED_FLG_UpdateSelection)) {
      return;
    }
    action = 1;
  } else if (pending == VIM_PENDING_z) {
    if (character != 'z') {
      vim_clear_count(vim);
      return;
    }
    action_repeat = vim_take_count(vim);
    if (!vim_queue_simple(vim, &queue, ED_NavCenterCameraCursor, 0)) {
      return;
    }
    action = 1;
  } else {
    switch (character) {
      case '0':
        action_repeat = vim_take_count(vim);
        if (action_repeat != 1 ||
            !vim_queue_simple(vim, &queue, ED_NavBeginningOfLine,
                              ED_FLG_UpdateSelection)) {
          if (action_repeat != 1) {
            return;
          }
          return;
        }
        action = 1;
        break;
      case '^':
      case '$':
      case 'h':
      case 'j':
      case 'k':
      case 'l':
      case 'H':
      case 'M':
      case 'L':
      case 'w':
      case 'e':
      case 'W':
      case 'E':
      case 'b':
      case 'B':
      case '{':
      case '}':
      case '%': {
        action_repeat = vim_take_count(vim);
        if (vim->visual_linewise && (character == 'h' || character == 'l')) {
          action = 1;
          break;
        }
        EditorCommands command = ED_NavLeft;
        uint32_t flags = ED_FLG_UpdateSelection;
        if (character == 'w' || character == 'e' ||
            character == 'W' || character == 'E' || character == 'B') {
          uint32_t queued = 0;
          if (character == 'w') {
            queued = vim_queue_word_right(ctx, vim, &queue,
                                          action_repeat, flags);
          } else if (character == 'e') {
            queued = vim_queue_word_end(ctx, vim, &queue,
                                        action_repeat, flags);
          } else if (character == 'W') {
            queued = vim_queue_chunk_right(ctx, vim, &queue,
                                           action_repeat, flags);
          } else if (character == 'E') {
            queued = vim_queue_chunk_end(ctx, vim, &queue,
                                         action_repeat, flags);
          } else {
            queued = vim_queue_chunk_left(ctx, vim, &queue,
                                          action_repeat, flags);
          }
          if (!queued) {
            return;
          }
          action_repeat = 1;
          action = 1;
          break;
        }
        switch (character) {
          case '^': command = ED_NavFirstNonemptyOfLine; break;
          case '$': command = ED_NavEndOfLine; break;
          case 'h': command = ED_NavLeft; break;
          case 'j': command = ED_NavLineDown; break;
          case 'k': command = ED_NavLineUp; break;
          case 'l': command = ED_NavRight; break;
          case 'H': command = ED_NavCursorTopScreen; flags |= ED_FLG_ResetCamera; break;
          case 'M': command = ED_NavCursorCenterScreen; flags |= ED_FLG_ResetCamera; break;
          case 'L': command = ED_NavCursorBottomScreen; flags |= ED_FLG_ResetCamera; break;
          case 'w': command = ED_NavWordRight; break;
          case 'e': command = ED_NavWordEnd; break;
          case 'W':
          case 'E': command = ED_NavChunkRight; break;
          case 'b': command = ED_NavWordLeft; break;
          case 'B': command = ED_NavChunkLeft; break;
          case '{': command = ED_NavEmptyBlockUp; break;
          case '}': command = ED_NavEmptyBlockDown; break;
          case '%': command = ED_NavMatchingEncloser; break;
          default: break;
        }
        if (!vim_queue_simple(vim, &queue, command, flags)) {
          return;
        }
        action = 1;
      } break;
      case 'G': {
        uint32_t had_count = vim->count_active;
        action_repeat = vim_take_count(vim);
        if (had_count) {
          if (!vim_queue_goto_line(ctx, vim, &queue, action_repeat, 1)) {
            return;
          }
          action_repeat = 1;
        } else if (!vim_queue_simple(vim, &queue, ED_NavContentEnd,
                                     ED_FLG_UpdateSelection)) {
          return;
        }
        action = 1;
      } break;
      case 'g':
        vim->pending = VIM_PENDING_G;
        return;
      case 'z':
        vim->pending = VIM_PENDING_z;
        return;
      case 'f':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Character;
        vim->find_direction = VIM_FIND_Forward;
        return;
      case 'F':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Character;
        vim->find_direction = VIM_FIND_Backward;
        return;
      case 't':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Till;
        vim->find_direction = VIM_FIND_Forward;
        return;
      case 'T':
        vim->pending = VIM_PENDING_Find;
        vim->find_kind = VIM_FIND_Till;
        vim->find_direction = VIM_FIND_Backward;
        return;
      case 'V': {
        vim_take_count(vim);
        Temp scratch = scratch_begin(vim->storage);
        uint64_t cursor = 0;
        if (!vim_get_single_cursor(scratch.arena, ctx, &cursor)) {
          scratch_end(scratch);
          feed_queue_warning(str8_lit("Visual line mode requires one cursor"));
          return;
        }
        vim->visual_linewise = 1;
        vim->visual_anchor_valid = 1;
        vim->visual_from_editor_selection = 0;
        vim->visual_anchor_offset = cursor;
        scratch_end(scratch);
        action = 1;
        break;
      }
      case 'v':
        vim_take_count(vim);
        action = 1;
        break;
      case 'd':
      case 'D': {
        action_repeat = vim_take_count(vim);
        if (vim->visual_linewise) {
          uint64_t first_line = 0;
          uint64_t line_count = 0;
          if (!vim_visual_line_span(ctx, vim, &first_line, &line_count) ||
              !vim_queue_delete_line_span(ctx, vim, &queue, first_line,
                                          line_count, 1)) {
            return;
          }
          action_repeat = 1;
        } else if (!vim_queue_simple(vim, &queue, ED_DelDeleteChar, 0)) {
          return;
        }
        vim_set_mode(vim, VIM_MODE_Command);
        action = 1;
      } break;
      case 'x':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_simple(vim, &queue, ED_RequestClipboardCut, 0)) {
          return;
        }
        vim_set_mode(vim, VIM_MODE_Command);
        action = 1;
        break;
      case 'y':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_simple(vim, &queue, ED_RequestClipboardCopy, 0) ||
            !vim_queue_simple(vim, &queue, ED_SelectionClearSelections, 0)) {
          return;
        }
        vim_set_mode(vim, VIM_MODE_Command);
        action = 1;
        break;
      case 'c':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_simple(vim, &queue, ED_DelDeleteChar, 0)) {
          return;
        }
        vim_set_mode(vim, VIM_MODE_Insert);
        action = 1;
        break;
      case 'p':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_repeated_simple(vim, &queue, ED_RequestClipboardPaste,
                                       0, action_repeat)) {
          return;
        }
        vim_set_mode(vim, VIM_MODE_Command);
        action_repeat = 1;
        action = 1;
        break;
      case 'P':
        action_repeat = vim_take_count(vim);
        if (!vim_queue_repeated_simple(vim, &queue,
                                       ED_RequestClipboardPasteBeforeCursor,
                                       0, action_repeat)) {
          return;
        }
        vim_set_mode(vim, VIM_MODE_Command);
        action_repeat = 1;
        action = 1;
        break;
      default:
        vim_clear_count(vim);
        return;
    }
  }

  if (action) {
    vim_flush_commands(ctx, &queue, action_repeat);
  }
}

static void vim_escape(EditorCtx* ctx, VimPluginState* vim) {
  VimCommandQueue queue = {0};
  VimMode old_mode = vim->mode;
  if (!vim_queue_simple(vim, &queue, ED_SelectionClearSelections, 0)) {
    return;
  }
  if (old_mode == VIM_MODE_Command &&
      !vim_queue_simple(vim, &queue, ED_MCDropCursors, 0)) {
    return;
  }
  if (old_mode == VIM_MODE_Insert &&
      !vim_queue_simple(vim, &queue, ED_NavLeftNoNLAdvance, 0)) {
    return;
  }
  vim_set_mode(vim, VIM_MODE_Command);
  vim_clear_pending(vim);
  vim_clear_count(vim);
  vim->insert_session_start_valid = 0;
  vim->insert_session_start_offset = 0;
  vim_flush_commands(ctx, &queue, 1);
}

static uint32_t vim_record_insert_start(EditorCtx* ctx,
                                        VimPluginState* vim) {
  Temp scratch = scratch_begin(vim->storage);
  uint64_t offset = 0;
  uint32_t result = vim_get_single_cursor(scratch.arena, ctx, &offset);
  vim->insert_session_start_valid = result;
  vim->insert_session_start_offset = result ? offset : 0;
  scratch_end(scratch);
  return result;
}

static void vim_insert_indent_line(EditorCtx* ctx, VimPluginState* vim,
                                   EditorCommands command) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors) || cursors.size != 1) {
    scratch_end(scratch);
    feed_queue_warning(str8_lit("Ctrl-D/Ctrl-T requires one cursor"));
    return;
  }
  uint64_t cursor = cursors.array[0].cursor_off;
  uint64_t line = 0;
  EditorOffsetRange range = {0};
  if (!vim_get_current_line(ctx, cursor, &line) ||
      !vim_get_line_range(ctx, line, &range) || cursor < range.first_off ||
      cursor > range.last_off) {
    scratch_end(scratch);
    return;
  }

  VimCommandQueue queue = {0};
  if (!vim_queue_simple(vim, &queue, ED_SelectionClearSelections, 0) ||
      !vim_queue_move(vim, &queue, &range.first_off, 1, 0) ||
      !vim_queue_move(vim, &queue, &cursor, 1, ED_FLG_UpdateSelection) ||
      !vim_queue_simple(vim, &queue, command, 0) ||
      !vim_queue_simple(vim, &queue, ED_SelectionClearSelections, 0)) {
    scratch_end(scratch);
    return;
  }
  vim_flush_commands(ctx, &queue, 1);
  scratch_end(scratch);
}

static void vim_insert_ctrl_u(EditorCtx* ctx, VimPluginState* vim) {
  Temp scratch = scratch_begin(vim->storage);
  EditorCursorArray cursors = {0};
  if (!vim_get_cursors(scratch.arena, ctx, &cursors) || cursors.size != 1) {
    scratch_end(scratch);
    feed_queue_warning(str8_lit("Ctrl-U requires one cursor"));
    return;
  }

  uint64_t cursor = cursors.array[0].cursor_off;
  uint64_t line = 0;
  EditorOffsetRange line_range = {0};
  if (!vim_get_current_line(ctx, cursor, &line) ||
      !vim_get_line_range(ctx, line, &line_range)) {
    scratch_end(scratch);
    return;
  }

  uint64_t start = line_range.first_off;
  if (cursor == line_range.first_off && line > 1) {
    EditorOffsetRange previous = {0};
    if (vim_get_line_range(ctx, line - 1, &previous)) {
      start = previous.last_off;
    }
  } else if (vim->insert_session_start_valid &&
             vim->insert_session_start_offset >= line_range.first_off &&
             vim->insert_session_start_offset < cursor) {
    start = vim->insert_session_start_offset;
  }

  if (start < cursor) {
    VimCommandQueue queue = {0};
    if (vim_queue_simple(vim, &queue, ED_SelectionClearSelections, 0) &&
        vim_queue_move(vim, &queue, &start, 1, 0) &&
        vim_queue_move(vim, &queue, &cursor, 1, ED_FLG_UpdateSelection) &&
        vim_queue_simple(vim, &queue, ED_DelDeleteChar, 0)) {
      vim_flush_commands(ctx, &queue, 1);
      vim->insert_session_start_offset = start;
      vim->insert_session_start_valid = 1;
    }
  }
  scratch_end(scratch);
}

static void vim_process_insert_text(EditorCtx* ctx, UIState* state,
                                    VimPluginState* vim, String8 text) {
  if (text.size == 0) {
    return;
  }
  if (text.str == 0) {
    return;
  }
  if (mod_active(OS_KEY_MOD_Ctrl) && text.size == 1 &&
      (text.str[0] == 'd' || text.str[0] == 't' || text.str[0] == 'u')) {
    return;
  }

  VimCommandQueue queue = {0};
  EditorCommands command = vim->mode == VIM_MODE_Replace
                             ? ED_InsOverwriteInsertBuf : ED_InsInsert;
  if (vim_queue_command(vim, &queue, command, 0, text,
                        (String8Array){0}, (EditorOffsetArray){0})) {
    vim_flush_commands(ctx, &queue, 1);
  }
}

static void vim_process_text_event(EditorCtx* ctx, UIState* state,
                                   VimPluginState* vim, String8 text) {
  if (text.size == 0 || text.str == 0) {
    return;
  }

  if (vim_is_insert_like(vim)) {
    vim_process_insert_text(ctx, state, vim, text);
    return;
  }

  uint32_t non_ascii = 0;
  for (uint64_t index = 0; index < text.size; index += 1) {
    if ((uint8_t)(unsigned char)text.str[index] >= 0x80) {
      non_ascii = 1;
      break;
    }
  }
  if (non_ascii) {
    feed_queue_warning(str8_lit("Vim normal/visual commands accept ASCII text events only"));
    return;
  }

  for (uint64_t index = 0; index < text.size; index += 1) {
    if (vim_is_insert_like(vim)) {
      String8 remainder = str8(text.str + index, text.size - index);
      vim_process_insert_text(ctx, state, vim, remainder);
      break;
    }

    char character = text.str[index];
    uint32_t processed_control = 0;
    if (mod_active(OS_KEY_MOD_Ctrl)) {
      if (vim->mode == VIM_MODE_Visual && character == 'd') {
        VimCommandQueue queue = {0};
        if (vim_queue_simple(vim, &queue, ED_NavPageDown,
                             ED_FLG_UpdateSelection)) {
          vim_flush_commands(ctx, &queue, 1);
        }
        processed_control = 1;
      } else if (vim->mode == VIM_MODE_Visual && character == 'u') {
        VimCommandQueue queue = {0};
        if (vim_queue_simple(vim, &queue, ED_NavPageUp,
                             ED_FLG_UpdateSelection)) {
          vim_flush_commands(ctx, &queue, 1);
        }
        processed_control = 1;
      } else if (vim->mode == VIM_MODE_Command && character == 'd') {
        VimCommandQueue queue = {0};
        if (vim_queue_simple(vim, &queue, ED_NavPageDown, 0)) {
          vim_flush_commands(ctx, &queue, 1);
        }
        processed_control = 1;
      } else if (vim->mode == VIM_MODE_Command && character == 'u') {
        VimCommandQueue queue = {0};
        if (vim_queue_simple(vim, &queue, ED_NavPageUp, 0)) {
          vim_flush_commands(ctx, &queue, 1);
        }
        processed_control = 1;
      } else if (vim->mode == VIM_MODE_Command && character == 'j' &&
                 mod_active(OS_KEY_MOD_Alt)) {
        VimCommandQueue queue = {0};
        if (vim_queue_simple(vim, &queue, ED_MCDupCursorDown, 0)) {
          vim_flush_commands(ctx, &queue, 1);
        }
        processed_control = 1;
      } else if (vim->mode == VIM_MODE_Command && character == 'k' &&
                 mod_active(OS_KEY_MOD_Alt)) {
        VimCommandQueue queue = {0};
        if (vim_queue_simple(vim, &queue, ED_MCDupCursorUp, 0)) {
          vim_flush_commands(ctx, &queue, 1);
        }
        processed_control = 1;
      } else if (vim_is_insert_like(vim) &&
                 (character == 'd' || character == 't' || character == 'u')) {
        processed_control = 1;
      }
    }
    if (!processed_control) {
      if (vim->mode == VIM_MODE_Visual) {
        vim_process_visual(ctx, vim, character);
      } else {
        vim_process_normal(ctx, vim, character);
      }
    }
  }
  (void)state;
}

static void vim_handle_navigation_key(EditorCtx* ctx, UIState* state,
                                      VimPluginState* vim) {
  EditorCommands command = ED_NavLeft;
  char vim_motion = 0;
  uint32_t found = 1;
  if (key_match(OS_KEY_Left)) {
    command = ED_NavLeft;
    vim_motion = 'h';
  } else if (key_match(OS_KEY_Right)) {
    command = ED_NavRight;
    vim_motion = 'l';
  } else if (key_match(OS_KEY_Up)) {
    command = ED_NavLineUp;
    vim_motion = 'k';
  } else if (key_match(OS_KEY_Down)) {
    command = ED_NavLineDown;
    vim_motion = 'j';
  } else if (key_match(OS_KEY_Home)) {
    command = ED_NavBeginningOfLine;
  } else if (key_match(OS_KEY_End)) {
    command = ED_NavEndOfLine;
  } else if (key_match(OS_KEY_PageUp)) {
    command = ED_NavPageUp;
  } else if (key_match(OS_KEY_PageDown)) {
    command = ED_NavPageDown;
  } else {
    found = 0;
  }
  if (!found) {
    return;
  }

  if (vim_motion != 0 && vim->mode == VIM_MODE_Command) {
    vim_process_normal(ctx, vim, vim_motion);
    return;
  }
  if (vim_motion != 0 && vim->mode == VIM_MODE_Visual) {
    vim_process_visual(ctx, vim, vim_motion);
    return;
  }

  VimCommandQueue queue = {0};
  uint32_t flags = vim->mode == VIM_MODE_Visual ? ED_FLG_UpdateSelection : 0;
  if (vim_queue_simple(vim, &queue, command, flags)) {
    vim_flush_commands(ctx, &queue, 1);
  }
  (void)state;
}

static void vim_populate_presentation(EditorCtx* ctx, VimPluginState* vim) {
  Temp scratch = scratch_begin(vim->storage);
  EditorTextRun run = {0};
  uint64_t run_count = 1;
  if (vim->mode != VIM_MODE_Command) {
    run_count += 1;
  }
  if (vim->count_active) {
    run_count += 1;
  }
  if (vim->pending != VIM_PENDING_None) {
    run_count += 1;
  }
  run.array = (EditorEquippedText*)vim_arena_array(
      scratch.arena, sizeof(EditorEquippedText), run_count,
      FRED_Max(8, FRED_AlignOf(EditorEquippedText)), 1);
  if (run.array == 0) {
    scratch_end(scratch);
    return;
  }
  run.size = run_count;

  uint64_t index = 0;
  EditorEquippedText text = {0};
  text.text = str8_lit("VIM");
  text.color = vim->default_color;
  run.array[index++] = text;

  text = (EditorEquippedText){0};
  if (vim->mode == VIM_MODE_Insert) {
    text.text = str8_lit(" INSERT");
    text.color = vim->insert_color;
  } else if (vim->mode == VIM_MODE_Replace) {
    text.text = str8_lit(" REPLACE");
    text.color = vim->replace_color;
  } else if (vim->mode == VIM_MODE_Visual) {
    text.text = vim->visual_linewise ? str8_lit(" VISUAL LINE")
                                     : str8_lit(" VISUAL");
    text.color = vim->visual_color;
  }
  if (text.text.size != 0) {
    run.array[index++] = text;
  }

  if (vim->count_active) {
    text = (EditorEquippedText){0};
    text.text = str8_fmt(scratch.arena, " (%u)", vim->count);
    text.color = vim->default_color;
    run.array[index++] = text;
  }
  if (vim->pending != VIM_PENDING_None) {
    text = (EditorEquippedText){0};
    text.text = vim_pending_label(vim);
    text.color = vim->default_color;
    run.array[index++] = text;
  }

  ed_populate_user_defined_tray_text(ctx, &run, 0);

  EditorCursorStyle style = {0};
  if (vim_is_insert_like(vim)) {
    style.color = vim->insert_cursor_color;
  } else {
    style.color = vim->command_cursor_color;
    style.flags = ED_CURSOR_FLG_Embolden;
  }
  ed_apply_cursor_style(ctx, &style);
  scratch_end(scratch);
}

static void vim_read_color(EditorCtx* ctx, const char* key_text,
                           Vec4f* destination) {
  Temp scratch = scratch_begin(NULL);
  String8 key = str8((char*)key_text, 0);
  while (key_text[key.size] != 0) {
    key.size += 1;
  }
  KeyedConfigValue value = {0};
  config_query_config_value(scratch.arena, &key, &value);
  if (value.sort == CFG_SORT_Vec4fColor) {
    *destination = value.value.vec4f;
  }
  scratch_end(scratch);
}

static void vim_populate_colors(EditorCtx* ctx, VimPluginState* vim) {
  vim_read_color(ctx, "editor.colors.tray", &vim->default_color);
  vim_read_color(ctx, "diff.colors.ins", &vim->insert_color);
  vim_read_color(ctx, "diff.colors.del", &vim->replace_color);
  vim_read_color(ctx, "editor.colors.highlight_line_edit", &vim->visual_color);
  vim_read_color(ctx, "editor.colors.cursor", &vim->insert_cursor_color);
  vim_read_color(ctx, "editor.colors.vim_cursor_color",
                 &vim->command_cursor_color);
}

DEF_PLUGIN_EDITOR_INPUT_HOOK() {
  EditorData data = {0};
  ed_fetch_persistent_data(ctx, &data);
  VimPluginState* vim = data.data != 0 ? (VimPluginState*)*data.data : 0;
  if (vim == 0 || vim->magic != VIM_PLUGIN_STATE_MAGIC) {
    return;
  }

  Temp command_scratch = scratch_begin(NULL);
  vim->storage = command_scratch.arena;
  vim->command_storage_used = 0;
  vim->command_storage_warning_emitted = 0;

  vim_sync_editor_selection(ctx, vim);

  VimMode mode_before_text = vim->mode;
  String8 text = os_text_event();
  os_eat_text_event();
  vim_process_text_event(ctx, state, vim, text);

  if (key_match(OS_KEY_Esc)) {
    vim_escape(ctx, vim);
  }

  if (vim_is_insert_like(vim)) {
    if (key_match(OS_KEY_D, .mods = OS_KEY_MOD_Ctrl)) {
      vim_insert_indent_line(ctx, vim, ED_SpecUntab);
    }
    if (key_match(OS_KEY_T, .mods = OS_KEY_MOD_Ctrl)) {
      vim_insert_indent_line(ctx, vim, ED_SpecTab);
    }
    if (key_match(OS_KEY_U, .mods = OS_KEY_MOD_Ctrl)) {
      vim_insert_ctrl_u(ctx, vim);
    }
  }

  vim_handle_navigation_key(ctx, state, vim);

  if (key_match(OS_KEY_Backspace) && vim_is_insert_like(vim)) {
    VimCommandQueue queue = {0};
    if (vim_queue_simple(vim, &queue, ED_DelBackspaceChar, 0)) {
      vim_flush_commands(ctx, &queue, 1);
    }
  }
  if (key_match(OS_KEY_Delete) && vim_is_insert_like(vim)) {
    VimCommandQueue queue = {0};
    if (vim_queue_simple(vim, &queue, ED_DelDeleteChar, 0)) {
      vim_flush_commands(ctx, &queue, 1);
    }
  }
  if (key_match(OS_KEY_Return) && vim_is_insert_like(vim)) {
    VimCommandQueue queue = {0};
    if (vim_queue_simple(vim, &queue, ED_InsNewline, 0)) {
      vim_flush_commands(ctx, &queue, 1);
    }
  }

  if (!vim_is_insert_like(vim) && mode_before_text != vim->mode) {
    vim->insert_session_start_valid = 0;
  }
  if (vim_is_insert_like(vim) &&
      (mode_before_text != VIM_MODE_Insert &&
       mode_before_text != VIM_MODE_Replace)) {
    vim_record_insert_start(ctx, vim);
  }
  if (vim->mode == VIM_MODE_Visual && vim->visual_linewise) {
    vim_update_visual_line_selection(ctx, vim);
  }

  vim->storage = 0;
  vim->command_storage_used = 0;
  vim->command_storage_warning_emitted = 0;
  scratch_end(command_scratch);

  vim_populate_presentation(ctx, vim);
}

DEF_PLUGIN_EDITOR_INIT_HOOK() {
  EditorData data = {0};
  VimPluginState* vim = 0;

  if (!from_recompile) {
    ed_new_persistent_data(ctx, &data);
  } else {
    ed_fetch_persistent_data(ctx, &data);
    if (data.data != 0) {
      vim = (VimPluginState*)*data.data;
    }
    if (vim == 0 || vim->magic != VIM_PLUGIN_STATE_MAGIC) {
      ed_new_persistent_data(ctx, &data);
    }
  }

  if (data.data == 0) {
    return;
  }
  vim = (VimPluginState*)*data.data;
  if (vim == 0) {
    vim = push_array(data.arena, VimPluginState, 1);
    *data.data = vim;
  }
  if (vim == 0) {
    return;
  }
  if (vim->magic != VIM_PLUGIN_STATE_MAGIC) {
    memset(vim, 0, sizeof(*vim));
    vim->magic = VIM_PLUGIN_STATE_MAGIC;
    vim->mode = VIM_MODE_Command;
    vim->pending = VIM_PENDING_None;
    vim->operator_kind = VIM_OPERATOR_None;
    vim->find_kind = VIM_FIND_Character;
    vim->find_direction = VIM_FIND_Forward;
  }
  vim->storage = 0;
  vim->command_storage_used = 0;
  vim->command_storage_warning_emitted = 0;
  vim_populate_colors(ctx, vim);
}
