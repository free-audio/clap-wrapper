#pragma once

/*
    Storage for one CLAP event of any type the wrappers handle

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
*/

#include <clap/clap.h>

namespace ClapWrapper::detail::shared
{

typedef union clap_multi_event
{
  clap_event_header_t header;
  clap_event_note_t note;
  clap_event_midi_t midi;
  clap_event_midi_sysex_t sysex;
  clap_event_midi2_t midi2;
  clap_event_param_value_t param;
  clap_event_note_expression_t noteexpression;
} clap_multi_event_t;

}  // namespace ClapWrapper::detail::shared
