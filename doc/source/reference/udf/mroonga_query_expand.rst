``mroonga_query_expand()``
==========================

.. versionadded:: 7.07

Summary
-------

``mroonga_query_expand()`` UDF expands a query by synonyms in a
table.

Syntax
------

``mroonga_query_expand()`` has 4 required parameters::

  mroonga_query_expand(table_name,
                       term_column_name,
                       expanded_term_column_name,
                       query)

Usage
-----

Here is a synonyms table::

  CREATE TABLE synonyms (
    term varchar(255),
    synonym varchar(255),
    INDEX (term)
  ) ENGINE=Mroonga DEFAULT CHARSET=utf8mb4;
  INSERT INTO synonyms VALUES ('Rroonga', 'Rroonga');
  INSERT INTO synonyms VALUES ('Rroonga', 'Groonga Ruby');

Here is the example query that expands ``Rroonga`` in a query::

  SELECT mroonga_query_expand('synonyms',
                              'term',
                              'synonym',
                              'Mroonga Rroonga PGroonga') AS query;
  -- Mroonga ((Rroonga) OR (Groonga Ruby)) PGroonga

Privileges
----------

.. versionchanged:: 16.19

   ``mroonga_query_expand()`` checks privileges.

``mroonga_query_expand()`` requires table level ``SELECT`` privilege
(or database level or global ``SELECT`` privilege) for MySQL/MariaDB
tables that it reads. For example, the following tables are checked:

* The table specified by ``table_name``
* Tables referred by columns specified by ``term_column_name`` and
  ``expanded_term_column_name``
* Tables that have source columns of indexes in the table specified
  by ``table_name``. For example, a table that uses the table
  specified by ``table_name`` as its lexicon.

Column level ``SELECT`` privilege isn't enough. You need table level
``SELECT`` privilege.

``mroonga_query_expand()`` checks privileges of the current user.
If you use ``mroonga_query_expand()`` in a view, privileges of the
user who uses the view are checked even when the view is defined with
``SQL SECURITY DEFINER``. If you use ``mroonga_query_expand()`` in a
stored function or a stored procedure defined with ``SQL SECURITY
DEFINER``, privileges of the definer are checked. You can use it to
allow users who don't have ``SELECT`` privilege to use
``mroonga_query_expand()``.

You can't use internal tables whose names start with ``#sql`` such as
``#sql-...`` that may be left by ``ALTER TABLE``.

.. warning::

   You can also use a table that doesn't exist in MySQL/MariaDB such
   as a table created by :doc:`mroonga_command`. Its privileges
   aren't checked because it isn't protected by the privilege control
   of MySQL/MariaDB. Don't put confidential data in such tables on a
   multi-user system that relies on privilege separation of accounts.

Parameters
----------

Required parameters
^^^^^^^^^^^^^^^^^^^

There are 4 required parameters.

``table_name``
""""""""""""""

It specifies the table name that has synonyms. It must be a table in
the current database.

``term_column_name``
""""""""""""""""""""

It specifies the column name that has terms to be expanded.

``expanded_term_column_name``
"""""""""""""""""""""""""""""

It specifies the column name that has expanded terms.

``query``
"""""""""

It specifies the query to be expanded.

Return value
------------

It returns the expanded query.
